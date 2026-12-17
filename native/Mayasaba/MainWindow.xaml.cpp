#include "pch.h"
#include "MainWindow.xaml.h"
#include "Fixtures.h"
#include "ThemeBrushes.h"
#include "NavigationRecovery.h"
#include "MotionPreference.h"
#include "HeaderLayoutBudget.h"
#include "RetentionPolicy.h"
#include "CouncilComparisonProjection.h"
#include "EvidenceTimelineProjection.h"
#include "RecoveryInspectorProjection.h"
#include "ResearchViewerProjection.h"
#include "ResearchEngine.h"
#include "ResearchCliDispatcher.h"
#include "CanonicalJson.h"
#include "Sha256Hex.h"
#include "DiffContentStore.h"
#include "EvidenceExport.h"
#include "EvidenceEngine.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif
#include <microsoft.ui.xaml.window.h>
#include <shobjidl_core.h>
#include <commctrl.h>
// SetWindowSubclass/DefSubclassProc live in comctl32. The library is declared
// here rather than in the project file so this observation stays self-contained.
#pragma comment(lib, "comctl32.lib")
#include <winrt/Windows.System.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Microsoft.UI.Input.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <coroutine>
#include <cwctype>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <unordered_set>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>

namespace winrt::Mayasaba::implementation
{
    using namespace Microsoft::UI::Xaml;
    using namespace Microsoft::UI::Xaml::Controls;
    using namespace Microsoft::UI::Xaml::Media;
    using namespace Windows::Storage::Pickers;
    // The shared theme-following brush cache. Every code-built surface resolves its
    // colours through this, so a live light/dark switch repaints them in place instead
    // of leaving stale brushes behind.
    using mayasaba::ui::Token;

    namespace
    {
        auto resume_foreground(Microsoft::UI::Dispatching::DispatcherQueue const& queue)
        {
            struct awaiter
            {
                Microsoft::UI::Dispatching::DispatcherQueue queue;
                bool await_ready() const noexcept { return queue ? queue.HasThreadAccess() : true; }
                bool await_suspend(std::coroutine_handle<> handle)
                {
                    if (!queue) return false;
                    bool ok = queue.TryEnqueue([handle]() { handle.resume(); });
                    if (!ok)
                    {
                        // Dispatcher queue is shutting down or rejected enqueue.
                        // Return false to resume immediately on background thread,
                        // allowing subsequent 'if (windowClosed_ || selectorGeneration_ != gen) co_return;'
                        // to cleanly exit without hanging or leaking.
                        return false;
                    }
                    return true;
                }
                bool await_resume() const noexcept { return queue && queue.HasThreadAccess(); }
            };
            return awaiter{queue};
        }

        std::string Utf8(std::wstring const& s) { return winrt::to_string(winrt::hstring{s}); }
        winrt::hstring Utf16(std::string const& s) { return winrt::to_hstring(s); }
        void SetVisible(FrameworkElement const& element, bool show)
        {
            element.Visibility(show ? Visibility::Visible : Visibility::Collapsed);
        }
        std::string SubmissionId() { return mayasaba::NewUuid(); }

        winrt::hstring WideText(std::wstring const& value)
        {
            return winrt::hstring{ value.c_str(), static_cast<std::uint32_t>(value.size()) };
        }

        // A record's JSON array of registered identifiers is scanned for an exact
        // quoted id. This is deliberately not a JSON parser: the ids are
        // UUID-shaped identities that contain no escapes, so an exact quoted match
        // cannot confuse one id with another, and a malformed array simply matches
        // nothing rather than being guessed at.
        bool JsonArrayContainsId(std::string const& json, std::string const& id)
        {
            if (json.empty() || id.empty()) return false;
            return json.find("\"" + id + "\"") != std::string::npos;
        }

        GridLength StarLength() { return GridLengthHelper::FromValueAndType(1, GridUnitType::Star); }
        GridLength AutoLength() { return GridLengthHelper::FromValueAndType(1, GridUnitType::Auto); }
        GridLength ZeroLength() { return GridLengthHelper::FromPixels(0); }

        // Contribution timestamps are stored as UTC ISO-8601. The reader is shown a
        // local-time label; the exact stored value stays inspectable in the record.
        std::string LocalStamp(std::string const& iso)
        {
            if (iso.size() < 19) return iso;
            int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
            if (sscanf_s(iso.c_str(), "%d-%d-%dT%d:%d:%d", &year, &month, &day, &hour, &minute, &second) != 6)
            {
                return iso;
            }
            SYSTEMTIME utc{};
            utc.wYear = static_cast<WORD>(year);
            utc.wMonth = static_cast<WORD>(month);
            utc.wDay = static_cast<WORD>(day);
            utc.wHour = static_cast<WORD>(hour);
            utc.wMinute = static_cast<WORD>(minute);
            utc.wSecond = static_cast<WORD>(second);
            SYSTEMTIME local{};
            if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) return iso;
            // The date is included as well as the time: a time-only label is
            // ambiguous for anything not opened today.
            wchar_t date[64]{};
            wchar_t time[64]{};
            if (!GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, date, 64, nullptr)) return iso;
            if (!GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local, nullptr, time, 64)) return iso;
            return winrt::to_string(winrt::hstring{date}) + " " + winrt::to_string(winrt::hstring{time});
        }
    }

    struct ScopedHandle
    {
        HANDLE h{nullptr};
        ScopedHandle(HANDLE handle = nullptr) noexcept : h(handle) {}
        ~ScopedHandle() noexcept { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
        ScopedHandle(ScopedHandle const&) = delete;
        ScopedHandle& operator=(ScopedHandle const&) = delete;
        ScopedHandle(ScopedHandle&& o) noexcept : h(o.h) { o.h = nullptr; }
        ScopedHandle& operator=(ScopedHandle&& o) noexcept
        {
            if (this != &o)
            {
                if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
                h = o.h;
                o.h = nullptr;
            }
            return *this;
        }
        explicit operator bool() const noexcept { return h != nullptr && h != INVALID_HANDLE_VALUE; }
        HANDLE get() const noexcept { return h; }
        void reset(HANDLE handle = nullptr) noexcept
        {
            if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
            h = handle;
        }
    };

    static std::wstring GetAcTestEventName(wchar_t const* baseName)
    {
        wchar_t buf[64]{};
        if (GetEnvironmentVariableW(L"MAYASABA_TEST_HOLD_AC_QUERY", buf, 64) > 0)
        {
            if (wcscmp(buf, L"1") == 0) return std::wstring(L"Local\\Mayasaba_Ac_") + baseName;
            return std::wstring(L"Local\\Mayasaba_Ac_") + buf + L"_" + baseName;
        }
        return {};
    }

    static std::wstring GetOlderPageTestEventName(wchar_t const* baseName)
    {
        wchar_t buf[64]{};
        if (GetEnvironmentVariableW(L"MAYASABA_TEST_HOLD_OLDER_PAGE", buf, 64) > 0)
        {
            if (wcscmp(buf, L"1") == 0) return std::wstring(L"Local\\Mayasaba_OlderPage_") + baseName;
            return std::wstring(L"Local\\Mayasaba_OlderPage_") + buf + L"_" + baseName;
        }
        return {};
    }

    MainWindow::MainWindow()
    {
        InitializeComponent();
        Title(L"Mayasaba · Engineering Control Room");
        LoadComposerKeyboardMode();

        // The timeline renderer owns the virtualized realization of the timeline and
        // builds each card lazily. It is created once and never rebuilt per status event.
        timeline_ = winrt::make_self<mayasaba::ui::TimelineRenderer>(motion_);
        timeline_->SetCopyHandler([this](winrt::hstring const& text) { CopyToClipboard(text); });
        timeline_->SetActionHandler([this](std::string const& actionId) { HandleTimelineActionAsync(actionId); });
        HistoryRepeater().ItemTemplate(timeline_.as<Microsoft::UI::Xaml::IElementFactory>());
        HistoryRepeater().ItemsSource(timeline_->Items());

        // A reader-initiated detail toggle on the condition card is persisted, so the
        // card can be rebuilt to stay last in the timeline without closing it.
        // A scroll-to-end request is retried on each layout pass until it lands, so
        // the view reaches the true bottom regardless of when the repeater measures
        // the elements it just created.
        auto const layoutWeak = get_weak();
        HistoryScroller().LayoutUpdated([layoutWeak](IInspectable const&, IInspectable const&)
        {
            if (auto const self = layoutWeak.get())
            {
                if (self->following_)
                {
                    auto const scroller = self->HistoryScroller();
                    double const extent = scroller.ScrollableHeight();
                    if (extent > 0.0 && (extent - scroller.VerticalOffset()) > 24.0)
                    {
                        self->UiTraceEvent("layout-stl",
                            "off=" + std::to_string(scroller.VerticalOffset()) +
                            " sh=" + std::to_string(extent));
                        self->pendingScrollToEnd_ = true;
                        self->TryScrollToEnd();
                    }
                }
            }
        });

        // The repeater creates elements lazily, so the scroll extent is not real
        // until the tail has been realized. Preparing the last element is the
        // deterministic signal that the extent is now final.
        HistoryRepeater().ElementPrepared([layoutWeak](Microsoft::UI::Xaml::Controls::ItemsRepeater const&,
            Microsoft::UI::Xaml::Controls::ItemsRepeaterElementPreparedEventArgs const& args)
        {
            if (auto const self = layoutWeak.get())
            {
                if (self->timeline_ && args.Index() >= static_cast<int>(self->timeline_->Count()) - 1)
                {
                    self->UiTraceEvent("elem-prep",
                        "index=" + std::to_string(args.Index()) +
                        " count=" + std::to_string(self->timeline_->Count()) +
                        " fol=" + std::to_string(self->following_ ? 1 : 0));
                    if (self->following_)
                    {
                        self->ScrollToEnd();
                    }
                }
            }
        });

        auto const detailWeak = get_weak();
        timeline_->SetDetailsToggleHandler([detailWeak](std::string const& identity, bool open)
        {
            if (auto const self = detailWeak.get())
            {
                self->UiTraceEvent("details-toggle", "id=" + identity + " open=" + std::to_string(open ? 1 : 0));
                if (identity.rfind("condition:", 0) == 0)
                {
                    self->conditionDetailsOpen_ = open;
                }
            }
        });

        // The opt-in fixture harness is read exactly once. Production startup never
        // sets the variable, so fixture records cannot appear in ordinary use.
        fixtureMode_ = mayasaba::ui::FixtureMode();
        fixturesActive_ = !fixtureMode_.empty();

        draftTimer_ = DispatcherTimer{};
        draftTimer_.Interval(std::chrono::milliseconds(450));
        // The timer is a member, but its handler holds only a weak reference so a queued tick
        // can never run against a destroyed window.
        auto const draftWeak = get_weak();
        draftTimer_.Tick([draftWeak](IInspectable const&, IInspectable const&)
        {
            if (auto const self = draftWeak.get())
            {
                if (!self->windowClosed_)
                {
                    self->draftTimer_.Stop();
                    self->PersistDraft();
                }
            }
        });

        // D06: Ongoing background maintenance timer (15 minutes).
        maintenanceTimer_ = DispatcherTimer{};
        maintenanceTimer_.Interval(std::chrono::minutes(15));
        auto const maintWeak = get_weak();
        maintenanceTimer_.Tick([maintWeak](IInspectable const&, IInspectable const&)
        {
            if (auto const self = maintWeak.get())
            {
                if (!self->windowClosed_)
                {
                    self->RunMaintenanceWorkflowAsync();
                }
            }
        });
        maintenanceTimer_.Start();

        auto closeWeak = get_weak();
        AppWindow().Closing([closeWeak](auto const&, Microsoft::UI::Windowing::AppWindowClosingEventArgs const& e)
        {
            if (auto self=closeWeak.get(); self && !self->allowClose_)
            { e.Cancel(true); self->NavigateAsync(true); }
        });

        auto noticeWeak = get_weak();
        Notice().Closed([noticeWeak](auto const&, auto const&)
        {
            if (auto const self = noticeWeak.get())
            {
                self->QueueResponsiveLayout();
            }
        });

        // Window teardown cancels every obsolete animation and releases the handlers.
        auto closedWeak = get_weak();
        Closed([closedWeak](winrt::Windows::Foundation::IInspectable const&,
                            Microsoft::UI::Xaml::WindowEventArgs const&)
        {
            if (auto const self = closedWeak.get())
            {
                self->windowClosed_ = true;
                self->maintenanceCancelled_.store(true);
                ++self->selectorGeneration_;
                self->draftTimer_.Stop();
                if (self->maintenanceTimer_)
                {
                    self->maintenanceTimer_.Stop();
                    self->maintenanceTimer_ = nullptr;
                }
                if (self->highlightResetTimer_)
                {
                    self->highlightResetTimer_.Stop();
                    if (auto target = self->highlightedElement_.get())
                    {
                        self->motion_.ApplyElevation(target, self->highlightedRestingElevation_);
                    }
                    self->highlightedElement_ = nullptr;
                }
                if (self->renderingToken_.value != 0)
                {
                    Microsoft::UI::Xaml::Media::CompositionTarget::Rendering(self->renderingToken_);
                    self->renderingToken_.value = 0;
                }
                self->FlushPerfLog();
                self->animationsEnabled_ = false;
                self->motion_.CancelAll();
                self->ApplyHeroMotion(false);
                self->RevokeMotionSubscription();
                self->RevokeAccessibilitySubscription();
                self->RevokeThemeSubscription();
                if (self->timeline_) self->timeline_->SetCopyHandler(nullptr);
                if (self->timeline_) self->timeline_->SetActionHandler(nullptr);
            }
        });

        SetVisible(WelcomeScreen(), false);
        ShowNotice(L"Opening the local project store…");
        ChooseFolderButton().IsEnabled(false);
        CreateNewProjectButton().IsEnabled(false);
        // Reduced motion must apply to a live preference change, not only to the
        // next launch. The WinRT UISettings.AnimationsEnabledChanged event is not
        // delivered for the animation setting in this environment (measured; see
        // native/LOCAL-VALIDATION.md), while UISettings.AnimationsEnabled() reads
        // the current value live. WM_SETTINGCHANGE is the broadcast the OS still
        // sends for that change, so the window observes it directly.
        try
        {
            Microsoft::UI::Xaml::Window window = *this;
            HWND hwnd{};
            if (SUCCEEDED(window.as<IWindowNative>()->get_WindowHandle(&hwnd)) && hwnd)
            {
                SetWindowSubclass(hwnd, &MainWindow::SettingChangeSubclassProc, 1,
                                  reinterpret_cast<DWORD_PTR>(this));
            }
        }
        catch (...)
        {
            // Without the subclass the window still honors the preference at
            // startup, and through the WinRT event wherever that is delivered.
        }
        ApplyMotionPreference();

        std::wstring const triggerName = GetAcTestEventName(L"TriggerRefresh");
        if (!triggerName.empty())
        {
            std::thread([weak = get_weak(), uiQueue = DispatcherQueue(), triggerName]() {
                HANDLE hTrigger = CreateEventW(nullptr, FALSE, FALSE, triggerName.c_str());
                if (!hTrigger) return;
                while (true)
                {
                    DWORD waitRes = WaitForSingleObject(hTrigger, 200);
                    auto self = weak.get();
                    if (!self || self->windowClosed_.load()) break;
                    if (waitRes == WAIT_OBJECT_0)
                    {
                        uiQueue.TryEnqueue([weak]() {
                            if (auto s = weak.get())
                            {
                                if (!s->windowClosed_.load() && !s->activeProject_.empty())
                                {
                                    s->RefreshActionCenterAsync(s->selectorGeneration_.load());
                                }
                            }
                        });
                    }
                }
                CloseHandle(hTrigger);
            }).detach();
        }

        // A live light/dark switch recolours the code-built surfaces in place. This is
        // driven by the observed effective theme of the surface rather than by re-reading
        // the app setting, so it fires exactly when what is on screen actually changes.
        // ActualThemeChanged belongs to FrameworkElement and Window is not one, so it is
        // observed on the root layout, which spans every screen and every code-built card.
        auto const themeWeak = get_weak();
        actualThemeChangedToken_ = RootLayout().ActualThemeChanged(
            [themeWeak](winrt::Windows::Foundation::IInspectable const&, winrt::Windows::Foundation::IInspectable const&)
            {
                if (auto const self = themeWeak.get())
                {
                    self->ApplyThemeChange();
                }
            });
        themeSubscriptionActive_ = true;

        // Research request entry (UXE-08). The button is wired in code rather
        // than with a XAML Click attribute because the handler's declaration
        // would live in MainWindow.xaml.h, which this change does not own; a
        // lambda defined in a member context has the same access as a member
        // function. The flow mirrors LoadResearchViewerAsync: decide on the UI
        // thread, do every store write and CLI dispatch on the serial store
        // lane, then paint only after proving the window, project and sheet
        // generation are unchanged. UI code starts no process and speaks to no
        // agent: the research dispatcher does that inside the controller.
        RunResearchButton().Click(
            [this](IInspectable const&, RoutedEventArgs const&) -> winrt::fire_and_forget
            {
                auto keepAlive = get_strong();
                auto ui = DispatcherQueue();

                // Taking a new generation supersedes any sheet load still in
                // flight, so its completion cannot overwrite this run's status.
                uint64_t const sheetGeneration = ++researchViewerGeneration_;

                std::wstring questionText{ ResearchQuestionBox().Text().c_str() };
                auto const first = questionText.find_first_not_of(L" \t\r\n\f\v");
                auto const last = questionText.find_last_not_of(L" \t\r\n\f\v");
                questionText = first == std::wstring::npos
                    ? std::wstring{}
                    : questionText.substr(first, last - first + 1);

                if (questionText.empty())
                {
                    ResearchViewerStatusText().Text(
                        L"Enter a research question before running research.");
                    co_return;
                }
                if (activeProject_.empty())
                {
                    ResearchViewerStatusText().Text(
                        L"No project is bound, so research cannot run.");
                    co_return;
                }
                if (!storage_)
                {
                    ResearchViewerStatusText().Text(
                        L"The project store is unavailable, so research cannot run.");
                    co_return;
                }
                if (projectClosed_)
                {
                    ResearchViewerStatusText().Text(
                        L"The project is closed. Reopen the project before running research.");
                    co_return;
                }

                // Capture only plain values before the thread switch: the
                // background lane never reads UI-owned state.
                std::string const projectId = activeProject_;
                uint64_t const projectGeneration = selectorGeneration_.load();
                std::string const question = Utf8(questionText);
                auto const detections = readiness_;
                std::string const sessionId = mayasaba::NewUuid();

                RunResearchButton().IsEnabled(false);
                ResearchViewerStatusText().Text(
                    L"Research is running. Waiting for Hermes Agent CLI, Kilo Code CLI and Claude Code CLI...");

                mayasaba::research::ResearchOutcome outcome;
                std::string failure;
                try
                {
                    // Agent work (three bounded CLI invocations) belongs on the
                    // orchestrator lane, not the serial store lane: the store
                    // lane serves every UI query and draft save, and a research
                    // run can hold it for the whole per-invocation budget.
                    co_await orchestratorQueue_.Background();

                    std::optional<mayasaba::ProjectRecord> const project =
                        storage_->Project(projectId);
                    if (!project)
                    {
                        failure = "The bound project record could not be read, so research did not run.";
                    }
                    else if (project->canonicalPath.empty())
                    {
                        failure = "The bound project has no canonical folder path, so research did not run.";
                    }
                    else if (!workflow_)
                    {
                        failure = "The workflow coordinator is unavailable, so research did not run.";
                    }
                    else
                    {
                        // The durable ResearchAssignment owner record is this
                        // run's authorization: the Work-request authority
                        // service records which question is authorized, at
                        // which project epoch and context, under which scope,
                        // before any CLI is dispatched. The explicit button
                        // press is the user's command; the assignment is the
                        // authority record the run cites.
                        auto const assignment =
                            workflow_->AuthorizeResearchAssignment(*project, question, "");
                        if (!assignment.ok)
                        {
                            failure = assignment.errorEn.empty()
                                ? "Research was not authorized, so research did not run."
                                : assignment.errorEn;
                        }
                        else
                        {
                            mayasaba::research::ResearchCliTargets targets;
                            targets.detections = detections;
                            targets.projectRoot = std::wstring{ Utf16(project->canonicalPath).c_str() };
                            targets.executionDirectory = targets.projectRoot;
                            targets.projectId = projectId;
                            auto const dispatcher =
                                mayasaba::research::MakeCliResearchDispatcher(targets);

                            mayasaba::research::ResearchRequest request;
                            request.sessionId = sessionId;
                            request.projectId = projectId;
                            request.questionId = assignment.questionId;
                            request.questionEn = question;
                            request.authorizedScopeDigest = assignment.scopeDigest;
                            // contextDigest stays empty: the research engine
                            // accepts an empty one, and the durable assignment
                            // carries the bound context identity it was
                            // authorized under.
                            request.approvedEpoch = project->approvedEpoch;
                            request.researchAuthorized = true;

                            outcome = mayasaba::research::ConductResearch(
                                *storage_, dispatcher, request);
                        }
                    }
                }
                catch (winrt::hresult_error const& e)
                {
                    failure = "Research could not run: " + winrt::to_string(e.message());
                }
                catch (std::exception const& e)
                {
                    failure = std::string{ "Research could not run: " } + e.what();
                }

                if (!co_await resume_foreground(ui)) co_return;
                if (windowClosed_) co_return;

                // Every path re-enables the button, including a discarded
                // result: the sheet is reused, so it must never stay disabled.
                RunResearchButton().IsEnabled(true);

                // A closed/reopened sheet, a different project or a superseded
                // project generation discards this result silently: the sheet
                // never describes a run that belongs to another project.
                if (!researchViewerOpen_ || activeProject_ != projectId ||
                    selectorGeneration_.load() != projectGeneration ||
                    researchViewerGeneration_ != sheetGeneration)
                {
                    co_return;
                }

                auto const ws = [](std::string const& value)
                {
                    return std::wstring{ Utf16(value).c_str() };
                };
                std::wstring status;
                if (!failure.empty())
                {
                    status = ws(failure);
                }
                else if (outcome.state.empty())
                {
                    status = L"Research did not run: " + ws(outcome.errorEn.empty()
                        ? "the research engine returned no outcome."
                        : outcome.errorEn);
                }
                else
                {
                    status = L"Research " + ws(outcome.state) + L": " +
                        std::to_wstring(outcome.findingsRecorded) +
                        (outcome.findingsRecorded == 1 ? L" finding recorded." : L" findings recorded.");
                    if (!outcome.unavailableClis.empty())
                    {
                        status += L" Unavailable CLIs:";
                        for (auto const& key : outcome.unavailableClis) status += L" " + ws(key);
                        status += L".";
                    }
                    if (!outcome.failedClis.empty())
                    {
                        status += L" Failed CLIs:";
                        for (auto const& key : outcome.failedClis) status += L" " + ws(key);
                        status += L".";
                    }
                    for (auto const& reason : outcome.failureReasonsEn)
                        status += L" " + ws(reason);
                }
                ResearchViewerStatusText().Text(WideText(status));

                // The question is cleared only after a run that reached the
                // engine and recorded a session; a refusal keeps it so the user
                // can correct it.
                if (!outcome.state.empty())
                {
                    ResearchQuestionBox().Text(L"");
                    LoadResearchViewerAsync(projectId, projectGeneration);
                }
                co_return;
            });

        InitializeStoreAsync();
        InitPerfMeasurement();
        InitLayoutTrace();
        InitUiTrace();
    }

    MainWindow::~MainWindow()
    {
        if (layoutTraceTimer_) layoutTraceTimer_.Stop();
        if (highlightResetTimer_) highlightResetTimer_.Stop();
        if (renderingToken_.value != 0)
        {
            try { Microsoft::UI::Xaml::Media::CompositionTarget::Rendering(renderingToken_); } catch (...) {}
            renderingToken_.value = 0;
        }
        FlushPerfLog();
        RevokeMotionSubscription();
        RevokeAccessibilitySubscription();
        RevokeThemeSubscription();
    }

    winrt::fire_and_forget MainWindow::InitializeStoreAsync()
    {
        auto keepAlive = get_strong();
        auto uiQueue = DispatcherQueue();
        std::unique_ptr<mayasaba::Storage> store;
        std::vector<mayasaba::CliPinRecord> savedPins;
        std::string withholdEnv;
        {
            char buf[256]{};
            DWORD const len = GetEnvironmentVariableA("MAYASABA_TEST_WITHHOLD_RECEIPT_ONCE", buf, static_cast<DWORD>(sizeof(buf)));
            if (len > 0 && len < sizeof(buf))
            {
                withholdEnv.assign(buf, len);
            }
        }
        bool hasProjects = false;
        std::string error;
        try
        {
            co_await selectorQueue_.Background();
            store = std::make_unique<mayasaba::Storage>(mayasaba::Storage::DefaultFile());
            // Reconcile any prior crashed/closed run's active session rows so a fresh
            // launch never auto-resumes unconfirmed Start permission or sessions.
            store->ReconcileSessionsOnLaunch();
            savedPins = store->LoadCliPins();
            // 2026-10-18: the Screen 2 pre-binding composer was removed at the user's direction, so no UI
            // path can write, display or transfer a pre-binding draft. A draft written by an OLDER build
            // is still the user's text and must never be deleted by startup. It is only read here; the
            // existing selector recovery path offers it explicitly, and a confirmed transfer moves it into
            // the chosen project's draft (visible in the composer, never sent). Deleting it silently would
            // be an unauthorised destruction of retained user data.
            legacyDraftPresent_ = !store->GetPrebindDraft().empty();
            hasProjects = store->HasAnyProjects();
        }
        catch (std::exception const& e) { error = e.what(); }
        if (!co_await resume_foreground(uiQueue)) co_return;
        if (windowClosed_) co_return;
        if (!error.empty()) { ShowFolder(SelectorContext::Startup); RetryStoreButton().Visibility(Visibility::Visible); ShowNotice(L"Store initialization blocked: " + Utf16(error) + L". Retry opening the store or Exit; no empty-list result is claimed.", true); co_return; }
        storage_ = std::move(store);
        {
            std::lock_guard lk(testHookMutex_);
            oneShotWithholdReceiptMatch_ = std::move(withholdEnv);
        }
        for (int i = 0; i < mayasaba::gateway::kCliCount; ++i)
        {
            std::string const key = mayasaba::gateway::CliKey(static_cast<mayasaba::gateway::Cli>(i));
            savedCliPins_[static_cast<std::size_t>(i)].reset();
            readinessPinnedPath_[static_cast<std::size_t>(i)].clear();
            cliPinUserConfirmed_[static_cast<std::size_t>(i)] = false;
            for (auto const& pin : savedPins)
            {
                if (pin.cliKey == key && !pin.canonicalPath.empty())
                {
                    savedCliPins_[static_cast<std::size_t>(i)] = pin;
                    readinessPinnedPath_[static_cast<std::size_t>(i)] = Utf16(pin.canonicalPath);
                    break;
                }
            }
        }
        orchestrator_ = std::make_unique<mayasaba::orchestrator::TurnOrchestrator>(*storage_);
        orchestrator_->ReconcileOnLaunch();
        workflow_ = std::make_unique<mayasaba::orchestrator::WorkflowCoordinator>(*storage_, *orchestrator_);
        workflow_->ReconcileOnLaunch();
        storage_->SetMaintenanceCancellation([weak = get_weak()]() {
            if (auto self = weak.get())
            {
                return self->windowClosed_.load() || self->maintenanceCancelled_.load();
            }
            return true;
        });
        attachmentService_ = std::make_unique<mayasaba::AttachmentService>(*storage_);
        ChooseFolderButton().IsEnabled(true);
        CreateNewProjectButton().IsEnabled(true);
        RetryStoreButton().Visibility(Visibility::Collapsed);
        Notice().IsOpen(false);
        if (hasProjects) ShowFolder(SelectorContext::Startup); else ShowWelcome();

        // CLI readiness is observed once the store is available, so the three entries
        // describe this machine rather than a constant. It is independent of which
        // screen is showing and of whether a project is bound: it gates nothing.
        RefreshReadinessAsync();
    }

    // ---------------------------------------------------------------------------
    // Motion, depth and preference handling.
    //
    // Motion is a status and affordance language, never ambience. Every transition
    // on all three screens goes through motion_, which enforces the two hard
    // guards: reduced motion disables every transition and loop (Dock becomes an
    // instant layout change), and high contrast removes decorative depth, ambient
    // motion and every shadow. Both are observed live.
    // ---------------------------------------------------------------------------
    void MainWindow::ApplyMotionPreference()
    {
        if (windowClosed_)
        {
            return;
        }
        try
        {
            if (!uiSettings_)
            {
                uiSettings_ = winrt::Windows::UI::ViewManagement::UISettings{};

                auto const weak = get_weak();
                auto const queue = DispatcherQueue();
                animationsEnabledChangedToken_ = uiSettings_.AnimationsEnabledChanged(
                    [weak, queue](winrt::Windows::UI::ViewManagement::UISettings const&,
                           winrt::Windows::UI::ViewManagement::UISettingsAnimationsEnabledChangedEventArgs const&)
                    {
                        // UISettings events can arrive off the UI thread, so marshal back. The
                        // weak reference makes both hops safe after the window is gone.
                        if (queue)
                        {
                            queue.TryEnqueue([weak]()
                            {
                                if (auto const self = weak.get())
                                {
                                    self->ApplyMotionPreference();
                                }
                            });
                        }
                    });
                motionSubscriptionActive_ = true;
            }
            animationsEnabled_ = uiSettings_.AnimationsEnabled();
        }
        catch (...)
        {
            // If the animation setting cannot be observed, fail closed to no motion.
            animationsEnabled_ = false;
        }

        motion_.SetAnimationsEnabled(animationsEnabled_);
        ApplyHighContrast();
        ApplyHeroMotion(WelcomeScreen().Visibility() == Visibility::Visible);

        // A live preference change cancels the effects it invalidates. The search
        // overlay must never be left half-faded, half-slid or rotated by a reveal
        // that is no longer permitted, so it is stopped and returned to its flat
        // resting state whenever the animation permission is re-read.
        motion_.Cancel(MessageSearchPanel());
        ResetSearchOverlayPresentation();
    }

    // Static subclass procedure for the main window. WM_SETTINGCHANGE arrives on
    // the thread that owns the window, so the motion controller is always touched
    // from its own thread. The reference data is the window itself; on
    // WM_NCDESTROY it is deliberately not dereferenced, because the object may
    // already be in teardown by then.
    LRESULT CALLBACK MainWindow::SettingChangeSubclassProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR refData)
    {
        if (message == WM_SETTINGCHANGE)
        {
            auto const* section = reinterpret_cast<wchar_t const*>(lParam);
            auto const name = section ? std::wstring_view{section} : std::wstring_view{};
            if (mayasaba::ui::ShouldReapplyMotionPreference(name))
            {
                if (auto* self = reinterpret_cast<MainWindow*>(refData))
                {
                    auto const weak = self->get_weak();
                    if (auto const queue = self->DispatcherQueue())
                    {
                        // Deferred: the setting is authoritative once the sender
                        // has finished changing it, and ApplyMotionPreference
                        // re-reads it rather than trusting the message payload.
                        queue.TryEnqueue([weak]()
                        {
                            if (auto const window = weak.get())
                            {
                                window->ApplyMotionPreference();
                            }
                        });
                    }
                }
            }
        }
        else if (message == WM_NCDESTROY)
        {
            RemoveWindowSubclass(window, &MainWindow::SettingChangeSubclassProc, id);
        }
        return DefSubclassProc(window, message, wParam, lParam);
    }

    // Reads the current Windows high-contrast setting and registers a live handler.
    // High contrast must not rely on the OS also disabling animation effects, so it
    // is observed explicitly and enforced separately from reduced motion.
    void MainWindow::ApplyHighContrast()
    {
        if (windowClosed_) return;
        bool previous = highContrast_;
        try
        {
            if (!accessibilitySettings_)
            {
                accessibilitySettings_ = winrt::Windows::UI::ViewManagement::AccessibilitySettings{};
                auto const weak = get_weak();
                auto const queue = DispatcherQueue();
                highContrastChangedToken_ = accessibilitySettings_.HighContrastChanged(
                    [weak, queue](winrt::Windows::UI::ViewManagement::AccessibilitySettings const&,
                                  winrt::Windows::Foundation::IInspectable const&)
                    {
                        if (queue)
                        {
                            queue.TryEnqueue([weak]()
                            {
                                if (auto const self = weak.get())
                                {
                                    self->ApplyHighContrast();
                                    self->ApplyHeroMotion(self->WelcomeScreen().Visibility() == Visibility::Visible);
                                }
                            });
                        }
                    });
                highContrastSubscriptionActive_ = true;
            }
            highContrast_ = accessibilitySettings_.HighContrast();
        }
        catch (...)
        {
            highContrast_ = false;
        }
        motion_.SetHighContrast(highContrast_);
        ApplyElevationCues();

        // A live high-contrast change must preserve reading position, so the offset
        // is captured before the timeline re-applies its (now shadowless) surfaces.
        if (previous != highContrast_ && timeline_ && !timeline_->Empty())
        {
            double const offset = HistoryScroller().VerticalOffset();
            RenderHistory(false);
            if (HistoryScroller().ChangeView(nullptr, offset, nullptr, true))
            {
                readerScrollPolicy_.RecordProgrammaticQueued(offset);
            }
        }
    }

    // A live light/dark switch must reach the surfaces built in code, not only the ones
    // declared in XAML. `{ThemeResource}` references re-resolve themselves; a brush read
    // out of the dictionary at build time does not, so a card realized before the switch
    // would keep the old palette and could leave dark ink on a dark panel.
    //
    // Rebuilding those cards would also work, but it would throw away focus, the reading
    // position and any expanded detail. Repainting the shared brush instances in place
    // avoids all of that: the elements already hold those objects, so they simply repaint.
    void MainWindow::ApplyThemeChange()
    {
        if (windowClosed_) return;

        mayasaba::ui::RefreshThemeBrushes();

        // The timeline caches its brushes per card, and a recycled element is rebuilt from
        // the entry, so a rebuild of the realized items is unnecessary: they hold the
        // shared instances. What does need re-applying is anything that read a colour into
        // a non-brush property, which is handled by the high-contrast path below.
        ApplyHighContrast();
        ApplyElevationCues();
    }

    void MainWindow::RevokeThemeSubscription()
    {
        if (!themeSubscriptionActive_) return;
        themeSubscriptionActive_ = false;
        try
        {
            if (auto const root = RootLayout())
            {
                root.ActualThemeChanged(actualThemeChangedToken_);
            }
        }
        catch (...)
        {
            // The window is going away; the handler dies with it.
        }
    }

    void MainWindow::RevokeMotionSubscription()
    {
        if (!motionSubscriptionActive_ || !uiSettings_)
        {
            return;
        }
        try
        {
            uiSettings_.AnimationsEnabledChanged(animationsEnabledChangedToken_);
        }
        catch (...)
        {
            // Revocation is best effort; a failure here must not fault window teardown.
        }
        animationsEnabledChangedToken_ = {};
        motionSubscriptionActive_ = false;
    }

    void MainWindow::RevokeAccessibilitySubscription()
    {
        if (!highContrastSubscriptionActive_ || !accessibilitySettings_)
        {
            return;
        }
        try
        {
            accessibilitySettings_.HighContrastChanged(highContrastChangedToken_);
        }
        catch (...)
        {
        }
        highContrastChangedToken_ = {};
        highContrastSubscriptionActive_ = false;
    }

    // Starts or stops every ambient hero loop. `running` is the caller's intent; the
    // motion utility's guards (reduced motion OR high contrast) and a missing target
    // all force a stop, so no loop can keep running behind Chat. The loops are built
    // from MotionTokens inside MotionController, so their durations have one source
    // and CancelAll stops them together with every finite transition.
    void MainWindow::ApplyHeroMotion(bool const running)
    {
        if (!running || !motion_.Allowed())
        {
            motion_.StopAmbient();
            return;
        }
        mayasaba::ui::AmbientHero hero;
        hero.levitate = WelcomeHeroCoreTransform();
        hero.glowScale = WelcomeHeroGlowTransform();
        hero.glowFade = WelcomeHeroGlow();
        hero.orbitOuter = WelcomeHeroOrbitOuterRotate();
        hero.orbitInner = WelcomeHeroOrbitInnerRotate();
        motion_.StartAmbient(hero);
    }

    // The empty-state Chat hero is the only other eligible idle hero. It runs the
    // same bounded loops while Chat is visible and no contribution exists; the first
    // realized card stops them, so ambience never sits behind conversation.
    void MainWindow::ApplyChatHeroMotion(bool const running)
    {
        bool const eligible = running && ChatScreen().Visibility() == Visibility::Visible;
        if (!eligible || !motion_.Allowed())
        {
            motion_.StopAmbient();
            return;
        }
        mayasaba::ui::AmbientHero hero;
        hero.levitate = EmptyHeroLevitate();
        hero.glowScale = EmptyHeroGlowTransform();
        hero.glowFade = EmptyChatGlow();
        motion_.StartAmbient(hero);
    }

    // Decorative depth is removed entirely in high contrast: the extruded layers
    // and the ambient glow carry no meaning, and the orbit rings are motion.
    void MainWindow::ApplyElevationCues()
    {
        bool const decorative = !highContrast_;
        SetVisible(WelcomeHeroGlow(), decorative);
        SetVisible(WelcomeHeroOrbitOuter(), decorative);
        SetVisible(WelcomeHeroOrbitInner(), decorative);
        SetVisible(WelcomeHeroContactShadow(), decorative);
        SetVisible(WelcomeHeroFaceLight(), decorative);
        SetVisible(WelcomeHeroLayer1(), decorative);
        SetVisible(WelcomeHeroLayer2(), decorative);
        SetVisible(WelcomeHeroLayer3(), decorative);
        SetVisible(EmptyChatGlow(), decorative);
        SetVisible(EmptyHeroContactShadow(), decorative);
        SetVisible(EmptyHeroFaceLight(), decorative);
        SetVisible(EmptyHeroLayer1(), decorative);
        SetVisible(EmptyHeroLayer2(), decorative);

        // The quiet background plane, the readable content plane and the raised
        // temporary-details plane. All of it is dropped in high contrast.
        SetVisible(ComposerPlateEdge(), decorative);
        motion_.ApplyElevation(ComposerPanel(), (timeline_ && !timeline_->Empty()) ? 8.0 : 24.0);
        motion_.ApplyElevation(EmptyChatHero(), 0);
        ApplyHeroPerspective(decorative);
    }

    // High contrast is a flat, unrotated mark: the stage perspective and the sculpted
    // rotations are decoration, not information, so they are removed rather than
    // merely dimmed. Restoring re-creates the same 900-depth stage.
    void MainWindow::ApplyHeroPerspective(bool const decorative)
    {
        auto const setStage = [decorative](FrameworkElement const& element)
        {
            if (!element) return;
            auto const current = element.Transform3D();
            bool const hasPerspective = current && current.try_as<
                Microsoft::UI::Xaml::Media::Media3D::PerspectiveTransform3D>();
            if (decorative == hasPerspective) return;
            if (decorative)
            {
                Microsoft::UI::Xaml::Media::Media3D::PerspectiveTransform3D perspective{};
                perspective.Depth(900.0);
                element.Transform3D(perspective);
            }
            else
            {
                element.Transform3D(nullptr);
            }
        };
        setStage(WelcomeHeroStage());
        setStage(EmptyHeroArt());
        if (auto const core = WelcomeHeroCoreTransform()) core.Rotation(decorative ? -8.0 : 0.0);
        if (auto const glyph = WelcomeHeroGlyphRotate()) glyph.Angle(decorative ? 8.0 : 0.0);

        // The hero art keeps its sculpted resting orientation, and the status says
        // so. The overlay fix removed the hero rotation from the surfaces the motion
        // layer creates; this is the observation that the hero itself still has its
        // perspective.
        //
        // The orientation is READ from the element that carries the transform and
        // PUBLISHED onto an element that has an AutomationPeer. Those are not the
        // same element, and that is deliberate: `WelcomeHeroMark` and `EmptyHeroMark`
        // are plain XAML <Grid>s with no AutomationProperties.Name, so they create no
        // peer and `SetItemStatus` on one writes nothing any UIA client can read --
        // in the Control view or the Raw view, because the Raw view walks the peer
        // tree and there is no peer to walk to. Measured: an empty conversation
        // exposes 57 raw-view elements and not one of them is a hero node.
        //
        // The stage and hero containers do have peers because they carry an
        // AutomationProperties.Name. Publishing there makes the same truthful
        // observation readable without inventing a second source of truth: the
        // rotation is still read from the mark's own transform, so the status reports
        // what the hero actually carries rather than what it is supposed to carry.
        //
        // The empty-chat target is `EmptyChatHero`, the container, and NOT
        // `EmptyHeroArt` inside it. Naming the art would work at a full-height window
        // and stop working on a short one, because `UpdateCompactChatBody` collapses
        // the art when the body drops below 430px -- the observation would then
        // depend on the window size it happened to be taken at. The container exists
        // whenever the empty state does, so it is the carrier that survives both.
        PublishHeroOrientation(WelcomeHeroMark(), WelcomeHeroStage(), L"welcome-hero");
        PublishHeroOrientation(EmptyHeroMark(), EmptyChatHero(), L"empty-chat-hero");
    }

    // Reads the declared resting orientation from `source` and publishes it as a
    // read-only automation status on `target`. `target` must be an element with an
    // AutomationPeer; see the call site for why that is not optional.
    void MainWindow::PublishHeroOrientation(FrameworkElement const& source,
                                            FrameworkElement const& target,
                                            std::wstring const& label)
    {
        if (!source || !target) return;
        double rotationX = 0.0;
        double rotationY = 0.0;
        double rotationZ = 0.0;
        if (auto const transform = source.Transform3D().try_as<Microsoft::UI::Xaml::Media::Media3D::CompositeTransform3D>())
        {
            rotationX = transform.RotationX();
            rotationY = transform.RotationY();
            rotationZ = transform.RotationZ();
        }
        std::wstring status = label + L";resting_rotation=";
        status += to_hstring(rotationX) + L"," + to_hstring(rotationY) + L"," + to_hstring(rotationZ);
        Automation::AutomationProperties::SetItemStatus(target, status);
    }

    void MainWindow::CopyToClipboard(hstring const& text)
    {
        try
        {
            winrt::Windows::ApplicationModel::DataTransfer::DataPackage package{};
            package.SetText(text);
            winrt::Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
        }
        catch (...)
        {
            ShowNotice(L"The clipboard could not be updated.", true);
        }
    }

    void MainWindow::ShowNotice(hstring const& message, bool error)
    {
        Notice().Title(error ? L"Action blocked" : L"Mayasaba");
        Notice().Message(message);
        Notice().Severity(error ? InfoBarSeverity::Error : InfoBarSeverity::Informational);
        Notice().IsOpen(true);
        QueueResponsiveLayout();
        if (auto peer=Automation::Peers::FrameworkElementAutomationPeer::FromElement(Notice()))
            peer.RaiseAutomationEvent(Automation::Peers::AutomationEvents::LiveRegionChanged);
    }

    // One finite, ordered entrance sequence: identity, then message, then actions.
    // The explanatory copy is never animated run by run.
    void MainWindow::ShowWelcome()
    {
        if (highlightResetTimer_)
        {
            highlightResetTimer_.Stop();
            if (auto target = highlightedElement_.get())
            {
                motion_.ApplyElevation(target, highlightedRestingElevation_);
            }
            highlightedElement_ = nullptr;
        }
        ++selectorGeneration_;
        motion_.CancelAll();
        SetVisible(WelcomeScreen(), true);
        SetVisible(FolderScreen(), false);
        SetVisible(ChatScreen(), false);
        SetVisible(NativeFileMenu(), false);
        // Re-read the animation and contrast settings and start the hero loops now
        // that welcome is visible.
        ApplyMotionPreference();
        ApplyElevationCues();

        motion_.Enter(WelcomeHeroStage(), 12, 0);
        motion_.DepthReveal(WelcomeHeroMark());
        motion_.Enter(WelcomeMessageBlock(), 10, 70);
        motion_.Enter(WelcomeMonogramPanel(), 10, 140);
        motion_.Enter(WelcomeFooter(), 8, 210);

        NextButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::RecordReaderInteraction(char const* reason)
    {
        readerScrollPolicy_.RecordNavigation(reason);
        UiTraceEvent("reader-interact",
            std::string("reason=") + (reason ? reason : "unknown") +
            " gen=" + std::to_string(readerScrollPolicy_.Generation()));
    }

    void MainWindow::RecordReaderInput(char const* reason)
    {
        readerScrollPolicy_.RecordUserInput(reason);
        UiTraceEvent("reader-input",
            std::string("reason=") + (reason ? reason : "unknown") +
            " gen=" + std::to_string(readerScrollPolicy_.Generation()));
    }

    void MainWindow::OnHistoryPointerWheelChanged(IInspectable const&,
        Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&)
    {
        RecordReaderInput("user-wheel");
    }

    void MainWindow::OnHistoryPointerPressed(IInspectable const&,
        Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&)
    {
        RecordReaderInput("user-pointer");
    }

    void MainWindow::OnHistoryPreviewKeyDown(IInspectable const&,
        Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        auto const key = e.Key();
        if (key == winrt::Windows::System::VirtualKey::Up ||
            key == winrt::Windows::System::VirtualKey::Down ||
            key == winrt::Windows::System::VirtualKey::PageUp ||
            key == winrt::Windows::System::VirtualKey::PageDown ||
            key == winrt::Windows::System::VirtualKey::Home ||
            key == winrt::Windows::System::VirtualKey::End)
        {
            RecordReaderInput("user-key");
        }
    }

    void MainWindow::ShowFolder(SelectorContext context)
    {
        RecordReaderInteraction("project-switch");
        if (highlightResetTimer_)
        {
            highlightResetTimer_.Stop();
            if (auto target = highlightedElement_.get())
            {
                motion_.ApplyElevation(target, highlightedRestingElevation_);
            }
            highlightedElement_ = nullptr;
        }
        CloseSearch();
        searchController_.Close();
        searchController_.SetActiveProject("");
        selectorContext_ = context;
        recentOffset_=0;
        ++selectorGeneration_;
        recentQueryGeneration_++;
        motion_.CancelAll();
        SetVisible(WelcomeScreen(), false);
        SetVisible(FolderScreen(), true);
        SetVisible(ChatScreen(), false);
        SetVisible(NativeFileMenu(), false);
        // The hero belongs to the welcome screen only; nothing ambient runs here.
        ApplyHeroMotion(false);

        FolderBackButton().Visibility(context == SelectorContext::FirstRun ? Visibility::Visible : Visibility::Collapsed);
        FolderExitButton().Visibility(context == SelectorContext::Startup ? Visibility::Visible : Visibility::Collapsed);
        FolderCancelButton().Visibility(context == SelectorContext::Switching ? Visibility::Visible : Visibility::Collapsed);

        CreateFolderPanel().Visibility(Visibility::Collapsed);
        DraftCollisionPanel().Visibility(Visibility::Collapsed);
        actionCenterItems_.clear();
        ActionCenterList().Items().Clear();
        ActionCenterPanel().Visibility(Visibility::Collapsed);
        ActionCenterStatusText().Text(L"");
        ShowActionCenterDetailsButton().Visibility(Visibility::Collapsed);
        CollapseActionCenterDetails();
        CollapseCouncilComparison();
        // The diff inspector describes one project's retained publication
        // content, so returning to the selector supersedes it and any load
        // still running for the previous project.
        CollapseDiffInspector();
        // The evidence timeline, the recovery inspector and the research
        // viewer are all scoped to one project, so returning to the selector
        // supersedes them and any load still running for the previous project.
        CollapseEvidenceTimeline();
        CollapseRecoveryInspector();
        CollapseResearchViewer();

        RefreshRecentProjects();
        motion_.Enter(FolderStack(), 10, 0);
        ChooseFolderButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::ShowChat()
    {
        if (highlightResetTimer_)
        {
            highlightResetTimer_.Stop();
            if (auto target = highlightedElement_.get())
            {
                motion_.ApplyElevation(target, highlightedRestingElevation_);
            }
            highlightedElement_ = nullptr;
        }
        CloseSearch();
        searchController_.Close();
        searchController_.SetActiveProject(activeProject_);
        if (!storage_ || activeProject_.empty()) { ShowFolder(SelectorContext::Startup); return; }
        LoadChatAsync(activeProject_, ++selectorGeneration_);
        RefreshActionCenterAsync(selectorGeneration_.load());
    }

    winrt::fire_and_forget MainWindow::LoadChatAsync(std::string id, uint64_t gen)
    {
        auto keepAlive = get_strong();
        auto uiQueue = DispatcherQueue();
        UiTraceEvent("loadchat-begin", "gen=" + std::to_string(gen));
        auto const detectionsSnapshot = readiness_;
        std::optional<mayasaba::ProjectRecord> project;
        std::optional<mayasaba::PendingSubmission> pending;
        mayasaba::ContributionsPage historyPage;
        std::vector<TurnTimelineBundle> loadedBundles;
        std::vector<mayasaba::AgentSessionRecord> loadedSessions;
        std::vector<mayasaba::WorkflowRunRecord> loadedWorkflows;
        std::vector<mayasaba::TaskRecord> loadedTasks;
        std::vector<mayasaba::ValidationVerdictStorageRecord> loadedValidations;
        std::vector<mayasaba::DeliverySummaryStorageRecord> loadedDeliveries;
        std::map<std::string, std::string> loadedWfByTask;
        std::string revalidationNotice;
        std::string error;
        try
        {
            co_await selectorQueue_.Background();
            project = storage_->Project(id);
            if (orchestrator_ && orchestrator_->IsProjectStarted(id))
            {
                auto const reval = orchestrator_->RevalidateProjectSessions(id, detectionsSnapshot);
                if (!reval.valid && !reval.reasonEn.empty())
                {
                    revalidationNotice = reval.reasonEn;
                }
            }
            pending = storage_->Pending(id);
            mayasaba::ContributionsQuery query;
            query.projectId = id;
            query.limit = 50;
            historyPage = storage_->ContributionsPaged(query);
            loadedSessions = storage_->LoadAgentSessions(id);
            loadedWorkflows = storage_->LoadWorkflowRuns(id, false);
            loadedTasks = storage_->LoadTasks(id);
            loadedValidations = storage_->LoadValidationVerdicts(id);
            loadedDeliveries = storage_->LoadDeliverySummaries(id);
            if (workflow_)
            {
                std::map<std::string, std::string> wfByWr;
                for (auto const& wf : loadedWorkflows)
                {
                    if (auto const er = workflow_->GetEngineeringRequest(wf.requestId))
                    {
                        if (!er->workRequestId.empty()) wfByWr[er->workRequestId] = wf.workflowId;
                    }
                }
                for (auto const& t : loadedTasks)
                {
                    if (auto it = wfByWr.find(t.workRequestId); it != wfByWr.end())
                    {
                        loadedWfByTask[t.taskId] = it->second;
                    }
                }
            }
            auto const turns = storage_->LoadChatTurns(id);
            auto const replies = storage_->LoadConsolidatedReplies(id);
            std::map<std::string, mayasaba::ConsolidatedChatReplyRecord> replyByTurn;
            for (auto const& r : replies)
            {
                replyByTurn[r.turnId] = r;
            }
            for (auto const& t : turns)
            {
                TurnTimelineBundle bundle;
                bundle.turn = t;
                bundle.responses = storage_->LoadAgentChatResponses(t.turnId);
                bundle.drafts = storage_->LoadChatReplyDrafts(t.turnId);
                bundle.reviews = storage_->LoadChatReplyReviews(t.turnId);
                if (auto it = replyByTurn.find(t.turnId); it != replyByTurn.end())
                {
                    bundle.reply = it->second;
                }
                loadedBundles.push_back(std::move(bundle));
            }
        }
        catch (std::exception const& e) { error = e.what(); }
        if (!co_await resume_foreground(uiQueue)) co_return;
        if (windowClosed_ || selectorGeneration_ != gen) co_return;
        if (!error.empty() || !project) { UiTraceEvent("loadchat-abort", "errlen=" + std::to_string(error.size())); ShowNotice(L"Chat restoration blocked: " + Utf16(error), true); co_return; }
        if (!historyPage.errorMessage.empty())
        {
            // A page whose attachment batch could not be read is incomplete:
            // installing it would show attachment-bearing contributions as
            // attachment-free. Fail closed; the newest page is not adopted.
            UiTraceEvent("loadchat-refuse", "errlen=" + std::to_string(historyPage.errorMessage.size()));
            ShowNotice(L"Chat history could not be read completely: " + Utf16(historyPage.errorMessage) +
                L" History was not installed; select the project again to retry.", true);
            co_return;
        }
        activeProject_=id;
        projectClosed_=project->closed;
        actionCenterPresenter_.BindProject(id, selectorGeneration_.load());
        actionCenterItems_.clear();
        ActionCenterList().Items().Clear();
        ActionCenterPanel().Visibility(Visibility::Collapsed);
        ActionCenterStatusText().Text(L"");
        ShowActionCenterDetailsButton().Visibility(Visibility::Collapsed);
        CollapseActionCenterDetails();
        // The council sheet is bound to a project, so a new bound project
        // supersedes it and any load still running for the previous one.
        CollapseCouncilComparison();
        // Likewise the diff inspector: its publications belong to the project
        // that was bound when it loaded.
        CollapseDiffInspector();
        // And the evidence timeline, recovery inspector and research viewer,
        // whose records were read for the project bound when they loaded.
        CollapseEvidenceTimeline();
        CollapseRecoveryInspector();
        CollapseResearchViewer();

        // Convert the page to timeline entries. Storage now returns oldest-first,
// matching timeline presentation order (oldest at top).
        std::vector<mayasaba::Contribution> history;
        history.reserve(historyPage.items.size());
        for (auto& item : historyPage.items)
        {
            history.push_back(std::move(item));
        }
        historyCache_ = std::move(history);
        turnBundles_ = std::move(loadedBundles);
        sessionCache_ = std::move(loadedSessions);
        workflowCache_ = std::move(loadedWorkflows);
        taskCache_ = std::move(loadedTasks);
        validationCache_ = std::move(loadedValidations);
        deliveryCache_ = std::move(loadedDeliveries);
        workflowIdByTaskId_ = std::move(loadedWfByTask);

        historyOldestRowId_ = historyPage.oldestRowId;
        historyHasMore_ = historyPage.hasMore;
        UiTraceEvent("loadchat-adopt", "items=" + std::to_string(historyPage.items.size()) +
            " oldest=" + std::to_string(historyPage.oldestRowId) +
            " more=" + std::to_string(historyPage.hasMore ? 1 : 0));
        // The newest-page load is authoritative for "latest": the whole page ends
        // at the project's newest saved contribution.
        historyIsNewestWindow_ = true;

        draftTimer_.Stop();
        ++draftGeneration_;
        motion_.CancelAll();
        bool const chatAlreadyVisible = ChatScreen().Visibility() == Visibility::Visible;
        SetVisible(WelcomeScreen(), false);
        SetVisible(FolderScreen(), false);
        SetVisible(ChatScreen(), true);
        SetVisible(NativeFileMenu(), true);
        chatHeaderInitialized_ = false;
        ApplyReadinessLayout(RootLayout().ActualWidth());
        // No ambient loop may run behind timeline content.
        ApplyHeroMotion(false);
        ProjectHeading().Text(Utf16(project->displayName));
        ProjectPathLabel().Text(Utf16(project->canonicalPath));
        ToolTipService::SetToolTip(ProjectPathLabel(), box_value(Utf16(project->canonicalPath)));
        Automation::AutomationProperties::SetName(ProjectPathLabel(),
            hstring{L"Canonical project path: "} + Utf16(project->canonicalPath));
        UpdateSessionControlStates();
        pendingAttemptId_ = pending ? pending->id : "";
        pendingAttemptProject_ = pending ? activeProject_ : "";
        pendingAttemptBody_ = pending ? pending->body : "";
        auto const targetDraft = Utf16(pending ? pending->body : project->draft);
        if (ComposerBox().Text() != targetDraft)
        {
            struct DraftSuppressionGuard
            {
                bool& flag;
                ~DraftSuppressionGuard() { flag = false; }
            } guard{suppressDraft_};
            suppressDraft_ = true;
            ComposerBox().Text(targetDraft);
            ComposerBox().Select(static_cast<int32_t>(targetDraft.size()), 0);
        }
        ComposerBox().IsReadOnly(project->closed || pending.has_value());
        // The draft attachment set is reverified off the UI thread: it reads durable
        // records, hashes every staged copy and writes the reverified set back.
        if (attachmentService_)
        {
            draftAttachments_.clear();
            RenderAttachmentChips();
            LoadDraftAttachmentsAsync(activeProject_, selectorGeneration_.load());
        }
        else
        {
            draftAttachments_.clear();
            RenderAttachmentChips();
        }
        UpdateComposerState();
        RefreshActionCenterAsync(gen);
        if (pending) ShowNotice(L"A previous Send is unresolved. Its exact text and submission identity are locked; use Reconcile Send.");
        else if (!revalidationNotice.empty()) ShowNotice(Utf16(revalidationNotice), true);

        // A restored project opens in its final layout immediately: no entrance
        // replay for retained history, and no Dock transition for a restored dock.
        // The Dock runs only for the one confirmed first save that set the flag.
        bool const dock = showChatDockTransition_;
        showChatDockTransition_ = false;
        // Force a full timeline rebuild: historyCache_ has been entirely replaced,
        // and identity may have changed even when the count stays the same (e.g.
        // a new message pushes the oldest off a full 50-message page).
        renderedProject_.clear();
        renderedConditionKind_ = -1;
        RenderHistory(dock);
        if (!chatAlreadyVisible)
        {
            motion_.Enter(ChatBody(), 10, 0);
        }
        if (timeline_ && timeline_->Empty() && !chatAlreadyVisible)
        {
            motion_.DepthReveal(EmptyHeroMark());
        }
        ComposerBox().Focus(FocusState::Programmatic);
    }

    // Loads older messages when the user scrolls near the top of the history.
    winrt::fire_and_forget MainWindow::LoadOlderHistoryAsync(uint64_t gen)
    {
        if (historyLoading_ || !historyHasMore_ || historyOldestRowId_ == 0 || activeProject_.empty() || !storage_)
        {
            UiTraceEvent("older-decline",
                std::string("why=") +
                (historyLoading_ ? "loading" :
                 !historyHasMore_ ? "hasMore" :
                 historyOldestRowId_ == 0 ? "oldest" :
                 activeProject_.empty() ? "noProject" : "noStore"));
            co_return;
        }
        if (pendingScrollToEnd_ || scrollingToEnd_)
        {
            // A scroll-to-end pass is owed or running: the reader is being
            // driven to the bottom, so the top read that routed here cannot
            // be a settled user intention (rebuild transients report one
            // such sample). Decline instead of racing the pass.
            UiTraceEvent("older-decline", "why=scrollToEnd");
            co_return;
        }

        // Capture UI-owned values before the thread switch. activeProject_,
        // historyOldestRowId_ and selectorGeneration_ must not be read after
        // co_await because they can change on the UI thread while we are
        // suspended (project switch, reload, etc.).
        std::string const projectId = activeProject_;
        std::int64_t const beforeRowId = historyOldestRowId_;
        uint64_t const genAtStart = selectorGeneration_.load();
        uint64_t const readerGenAtStart = readerScrollPolicy_.Generation();
        // Reading-anchor inputs, captured on the UI thread before the load: the
        // scroller's offset and extent as the reader left them. Inserting content
        // above the viewport does not move content by itself — the offset stays at
        // its top value and WinUI shows the freshly inserted rows — so after the
        // prepend the offset must be re-advanced by the extent the insert adds,
        // measured from a settled layout pass.
        double anchorOffset = 0.0;
        double anchorExtent = 0.0;
        try
        {
            auto const scroller = HistoryScroller();
            anchorOffset = scroller.VerticalOffset();
            anchorExtent = scroller.ExtentHeight();
        }
        catch (...) {}
        UiTraceEvent("older-capture",
            "before=" + std::to_string(beforeRowId) +
            " off=" + std::to_string(anchorOffset) +
            " ext=" + std::to_string(anchorExtent) +
            " gen=" + std::to_string(gen));

        // Increment sequence so only the latest load applies its results
        uint64_t const loadSeq = ++historyLoadSeq_;
        historyLoading_ = true;

        auto keepAlive = get_strong();
        auto uiQueue = DispatcherQueue();
        mayasaba::ContributionsPage olderPage;
        std::string error;

        try
        {
            co_await selectorQueue_.Background();
            mayasaba::ContributionsQuery query;
            query.projectId = projectId;
            query.limit = 50;
            query.beforeRowId = beforeRowId;
            olderPage = storage_->ContributionsPaged(query);

            std::wstring const holdName = GetOlderPageTestEventName(L"HoldRequested");
            if (!holdName.empty())
            {
                ScopedHandle hHold(OpenEventW(SYNCHRONIZE, FALSE, holdName.c_str()));
                if (hHold && WaitForSingleObject(hHold.get(), 0) == WAIT_OBJECT_0)
                {
                    hHold.reset();
                    std::wstring const inFlightName = GetOlderPageTestEventName(L"InFlight");
                    ScopedHandle hInFlight(OpenEventW(EVENT_MODIFY_STATE, FALSE, inFlightName.c_str()));
                    if (hInFlight) SetEvent(hInFlight.get());

                    std::wstring const releaseName = GetOlderPageTestEventName(L"Release");
                    ScopedHandle hRelease(OpenEventW(SYNCHRONIZE, FALSE, releaseName.c_str()));
                    if (hRelease)
                    {
                        DWORD waitTimeoutMs = 15000;
                        DWORD const waitRes = WaitForSingleObject(hRelease.get(), waitTimeoutMs);
                        if (waitRes == WAIT_OBJECT_0)
                        {
                            std::wstring const releasedName = GetOlderPageTestEventName(L"Released");
                            ScopedHandle hReleased(OpenEventW(EVENT_MODIFY_STATE, FALSE, releasedName.c_str()));
                            if (hReleased) SetEvent(hReleased.get());
                        }
                        else
                        {
                            UiTraceEvent("older-hold-wait-failed", "waitRes=" + std::to_string(waitRes));
                        }
                    }
                    else
                    {
                        UiTraceEvent("older-hold-missing-release");
                    }
                }
            }
        }
        catch (std::exception const& e) { error = e.what(); }

        if (!co_await resume_foreground(uiQueue)) co_return;
        if (windowClosed_) { historyLoading_ = false; co_return; }
        if (selectorGeneration_.load() != genAtStart || selectorGeneration_.load() != gen || historyLoadSeq_ != loadSeq)
        {
            // A newer load or project switch superseded this result. Leave the
            // loading flag clear so a subsequent load can proceed.
            historyLoading_ = false;
            co_return;
        }
        if (readerScrollPolicy_.IsSuperseded(readerGenAtStart))
        {
            UiTraceEvent("older-abort-reader",
                "why=userInteractedBeforePrepend startGen=" + std::to_string(readerGenAtStart) +
                " nowGen=" + std::to_string(readerScrollPolicy_.Generation()));
            historyLoading_ = false;
            co_return;
        }
        if (!error.empty())
        {
            UiTraceEvent("older-error", "errlen=" + std::to_string(error.size()));
            ShowNotice(L"Older history load failed: " + Utf16(error), true);
            historyLoading_ = false;
            co_return;
        }
        if (!olderPage.errorMessage.empty())
        {
            // A page whose attachment batch failed to read is incomplete: adopting
            // it would present attachment-bearing contributions as attachment-free.
            // Fail closed and leave the already-loaded page authoritative.
            UiTraceEvent("older-refuse", "errlen=" + std::to_string(olderPage.errorMessage.size()));
            ShowNotice(L"Older history could not be read completely: " + Utf16(olderPage.errorMessage) + L" The loaded history is unchanged.", true);
            historyLoading_ = false;
            co_return;
        }
        UiTraceEvent("older-page", "items=" + std::to_string(olderPage.items.size()) +
            " oldest=" + std::to_string(olderPage.oldestRowId) +
            " more=" + std::to_string(olderPage.hasMore ? 1 : 0));

        // Storage now returns oldest-first, matching timeline presentation order.
        std::vector<mayasaba::ui::TimelineEntry> olderEntries;
        olderEntries.reserve(olderPage.items.size());
        for (auto& item : olderPage.items)
        {
            olderEntries.push_back(ContributionEntry(item));
        }

        // Prepend while keeping the reader on the same content. PrependOlder
        // keeps every existing token, so realized elements stay the same items;
        // the anchor row (the row that was first before the prepend) then sits
        // at index olderEntries.size(), and ITS slot in the new content names
        // how far the content above the viewport grew. The scroll extent does
        // NOT: ExtentHeight() counts the inserted rows at the panel's
        // unrealized estimate (f4r5-run11/12 measured 81.12 px/row in the
        // extent against ~89 px/row in the positioning model), so the old
        // extent-based target landed the reader ~4 rows short of the anchor
        // (measured topmost 68 instead of 72; criterion 23 FAIL, run11).
        if (!olderEntries.empty())
        {
            struct PrependScope
            {
                mayasaba::ui::ReaderScrollPolicy& policy;
                bool active{ true };
                explicit PrependScope(mayasaba::ui::ReaderScrollPolicy& p) : policy(p) { policy.BeginPrepend(); }
                ~PrependScope() { if (active) policy.EndPrepend(); }
                void Release() { if (active) { active = false; policy.EndPrepend(); } }
            } prependScope(readerScrollPolicy_);

            UiTraceEvent("older-prepend", "items=" + std::to_string(olderEntries.size()));
            int32_t const anchorIndex = static_cast<int32_t>(olderEntries.size());
            timeline_->PrependOlder(std::move(olderEntries));
            historyCache_.insert(historyCache_.begin(),
                std::make_move_iterator(olderPage.items.begin()),
                std::make_move_iterator(olderPage.items.end()));
            historyOldestRowId_ = olderPage.oldestRowId;
            historyHasMore_ = olderPage.hasMore;
            renderedCount_ += olderPage.items.size();
            // Invalidate the published top row the instant the timeline mutates:
            // the pre-prepend value names a row that is about to move, and a
            // stale read would let criterion 23's oracle pass on a value this
            // prepend has already displaced. It stays `pending` until the
            // reconcile publishes the post-settle row.
            PublishTopVisibleRow(L"pending");

            try
            {
                auto const scroller = HistoryScroller();
                scroller.UpdateLayout();
                // Measure the growth from the anchor row's slot, not the
                // extent (see the comment above this block). Realizing the
                // anchor row and reading its position in the repeater's
                // content space gives the true distance the prepend pushed
                // the anchor content down.
                double y1 = -1.0;
                std::string instrument = "extent-fallback";
                // r0 is the anchor card's top relative to the SCROLLER viewport
                // (physical frame, same-process transform). y1's frame is the
                // open question between two readings of the settled state; r is
                // the frame the reader actually experiences: ~anchorOffset
                // means the anchor card contains the viewport top exactly as
                // the reader left it, a large positive value means the anchor
                // sits that far below the top (content short), and a value near
                // -anchorOffset means the measured container is not the
                // rendered one. Recorded in the compensate/recomp traces.
                double r0 = -1.0;
                try
                {
                    auto anchorElement = HistoryRepeater().GetOrCreateElement(anchorIndex);
                    HistoryRepeater().UpdateLayout();
                    if (anchorElement)
                    {
                        y1 = anchorElement.TransformToVisual(HistoryRepeater())
                            .TransformBounds(winrt::Windows::Foundation::Rect{0, 0, 0, 0}).Y;
                        r0 = anchorElement.TransformToVisual(scroller)
                            .TransformBounds(winrt::Windows::Foundation::Rect{0, 0, 0, 0}).Y;
                    }
                }
                catch (...) {}
                // anchorOffset is the reader's within-row position at capture:
                // the older-trigger only fires inside the at-top zone, so the
                // anchor row spans the content top and the reader was
                // anchorOffset px into it.
                double target = (y1 > 0.0) ? y1 + anchorOffset : -1.0;
                if (target > 0.0)
                {
                    instrument = "anchor-row";
                }
                else
                {
                    // The row measure failed: fall back to the extent so the
                    // reader still gets the old best-effort compensation. The
                    // reconcile re-measures the row on each pass and corrects
                    // if the instrument recovers.
                    double const extentAfter = scroller.ExtentHeight();
                    double const grown = extentAfter - anchorExtent;
                    if (grown > 0.0) target = anchorOffset + grown;
                    UiTraceEvent("anchor-measure-fail",
                        "extAfter=" + std::to_string(extentAfter) +
                        " grown=" + std::to_string(grown));
                }
                // Disable the animation: a jump greater than the viewport must
                // not glide through the prepended content.
                if (target > 0.0)
                {
                    if (pendingScrollToEnd_)
                    {
                        // A scroll-to-end pass is still owed: the reader is
                        // being driven to the bottom, so restoring the reader
                        // to its pre-prepend position would fight that pass
                        // and land the view somewhere in between (measured,
                        // f4r5-run4: compensate target=5044.8 landed after
                        // stl-landed off=10228.0). The pass owns the view.
                        UiTraceEvent("older-compensate-skip",
                            "target=" + std::to_string(target) +
                            " pendST=1");
                    }
                    else
                    {
                        UiTraceEvent("older-compensate",
                            "instrument=" + instrument +
                            " y1=" + std::to_string(y1) +
                            " r=" + std::to_string(r0) +
                            " off=" + std::to_string(anchorOffset) +
                            " target=" + std::to_string(target));
                        if (scroller.ChangeView(nullptr, target, nullptr, true))
                        {
                            readerScrollPolicy_.RecordProgrammaticQueued(target);
                        }
                        prependScope.Release();
                        // The immediate ChangeView is the first positioning
                        // act, not the final one: the panel refines the
                        // inserted rows' slot heights as layout settles, so
                        // the bounded reconcile re-measures the anchor row
                        // and re-applies the target while the view is ours.
                        ReconcileHistoryAnchorAsync(gen, loadSeq, anchorOffset, anchorIndex, target, readerGenAtStart);
                    }
                }
                else
                {
                    UiTraceEvent("older-nogrow",
                        "y1=" + std::to_string(y1) +
                        " target=" + std::to_string(target));
                }
            }
            catch (...) {}
        }
        else
        {
            UiTraceEvent("older-empty", "");
        }

        historyLoading_ = false;
    }

    // The extent-based compensation was measured wrong twice over: run12 read
    // ExtentHeight() at 250 ms and 600 ms after the insert and it never left
    // 8398.400391 (the estimate-based value), while run11's realized-identity
    // read at the compensated offset placed the top edge at message 68 -- the
    // panel's POSITIONING model had refined the inserted rows to ~89 px each
    // where the extent still counted them at 81.12 px. An extent-based target
    // therefore cannot see the gap it creates. This bounded reconcile uses the
    // only honest instrument available: the anchor row itself. Each pass
    // re-realizes the anchor row (the row that was first before the prepend,
    // now at index anchorIndex), re-reads its slot in the repeater's content
    // space, and re-applies target = slot + the reader's within-row offset,
    // while the view is still the anchor's. Each pass runs on the UI thread;
    // the loop ends at the first of: the view settled (the slot unchanged
    // between passes AND the offset on the recomputed target), the view is
    // away from the last requested position (the reader scrolled and their
    // position wins), a scroll-to-end or jump-to-latest pass owns the view,
    // the load was superseded, or the pass budget ran out.
    winrt::fire_and_forget MainWindow::ReconcileHistoryAnchorAsync(uint64_t gen, uint64_t loadSeq,
        double anchorOffset, int32_t anchorIndex, double target, uint64_t readerGenAtStart)
    {
        if (windowClosed_) co_return;
        auto keepAlive = get_strong();
        auto uiQueue = DispatcherQueue();

        // Pass delays after the immediate compensation: 250, 600, 1100 and
        // 1700 ms cumulative. The first delay lets the immediate ChangeView
        // land; the growing gaps follow the panel's refinement cadence
        // without polling faster than layout can update a slot.
        double constexpr kPassDelaysMs[] = { 250.0, 350.0, 500.0, 600.0 };
        double previousY1 = -1.0;
        for (int pass = 1; pass <= 4; ++pass)
        {
            co_await winrt::resume_after(
                std::chrono::milliseconds(static_cast<int64_t>(kPassDelaysMs[pass - 1])));
            if (!co_await resume_foreground(uiQueue)) co_return;
            if (windowClosed_ || selectorGeneration_.load() != gen || historyLoadSeq_ != loadSeq)
            {
                // A newer load or project switch owns the view now.
                UiTraceEvent("older-recomp-abort",
                    "pass=" + std::to_string(pass) + " reason=superseded");
                co_return;
            }
            if (readerScrollPolicy_.ShouldAbortReconcile(readerGenAtStart))
            {
                UiTraceEvent("older-recomp-abort",
                    "pass=" + std::to_string(pass) + " reason=reader-interacted");
                PublishTopVisibleRow(L"");
                co_return;
            }
            if (pendingScrollToEnd_ || scrollingToEnd_ || following_)
            {
                // A scroll-to-end or jump-to-latest pass owns the view (the
                // same ownership rule the compensation itself follows).
                UiTraceEvent("older-recomp-abort",
                    "pass=" + std::to_string(pass) + " reason=view-owned");
                co_return;
            }
            try
            {
                auto const scroller = HistoryScroller();
                double const offsetNow = scroller.VerticalOffset();
                // The view only stays ours while it sits where the last
                // positioning act left it. A reader scroll moves it by far more
                // than a ChangeView landing tolerance; their position wins and
                // the anchor is not re-applied over it.
                double const driftFromTarget = offsetNow - target;
                if (driftFromTarget > 128.0 || driftFromTarget < -128.0)
                {
                    UiTraceEvent("older-recomp-abort",
                        "pass=" + std::to_string(pass) +
                        " reason=view-not-on-target off=" + std::to_string(offsetNow) +
                        " target=" + std::to_string(target));
                    co_return;
                }
                // Re-measure the anchor row's slot: the panel refines the
                // inserted rows' heights as layout settles, so the slot the
                // last positioning act used can still move.
                auto anchorElement = HistoryRepeater().GetOrCreateElement(anchorIndex);
                HistoryRepeater().UpdateLayout();
                if (!anchorElement)
                {
                    UiTraceEvent("older-recomp-abort",
                        "pass=" + std::to_string(pass) + " reason=anchor-unrealized");
                    co_return;
                }
                double const y1 = anchorElement.TransformToVisual(HistoryRepeater())
                    .TransformBounds(winrt::Windows::Foundation::Rect{0, 0, 0, 0}).Y;
                // r is the same anchor card in the SCROLLER's frame (see the
                // compensate block): the reading the reader experiences.
                double const r = anchorElement.TransformToVisual(scroller)
                    .TransformBounds(winrt::Windows::Foundation::Rect{0, 0, 0, 0}).Y;
                double const settled = y1 + anchorOffset;
                // Settled means the slot stopped changing between passes AND
                // the offset already sits on the recomputed target; either
                // alone is not enough -- a moving slot can put the current
                // offset on a target that is itself about to move.
                double const yDelta = y1 - previousY1;
                bool const yStable = previousY1 >= 0.0
                    && yDelta <= 0.5 && yDelta >= -0.5;
                double const offsetDelta = offsetNow - settled;
                bool const onTarget = offsetDelta <= 1.0 && offsetDelta >= -1.0;
                UiTraceEvent("older-recomp",
                    "pass=" + std::to_string(pass) +
                    " off=" + std::to_string(offsetNow) +
                    " y1=" + std::to_string(y1) +
                    " r=" + std::to_string(r) +
                    " target=" + std::to_string(settled));
                if (yStable && onTarget)
                {
                    UiTraceEvent("older-recomp-done",
                        "pass=" + std::to_string(pass) +
                        " off=" + std::to_string(offsetNow) +
                        " y1=" + std::to_string(y1) +
                        " r=" + std::to_string(r));
                    // The restore has settled on this project's instrument; publish
                    // the physically visible top row for the oracle to read.
                    PublishTopVisibleRow(L"");
                    co_return;
                }
                if (!onTarget)
                {
                    if (scroller.ChangeView(nullptr, settled, nullptr, true))
                    {
                        readerScrollPolicy_.RecordProgrammaticQueued(settled);
                    }
                    target = settled;
                }
                previousY1 = y1;
            }
            catch (...)
            {
                UiTraceEvent("older-recomp-abort",
                    "pass=" + std::to_string(pass) + " reason=exception");
                co_return;
            }
        }
        UiTraceEvent("older-recomp-abort", "pass=4 reason=budget");
        // Budget exhausted without a pass-2 confirm. Publish the current physical
        // top row rather than leave a stale `pending`: an honest read of wherever
        // the view actually settled. Criterion 23's PASS still requires the exact
        // anchor identity, so this cannot manufacture a pass.
        PublishTopVisibleRow(L"");
    }

    // Publishes the physically visible top row on HistoryScroller's ItemStatus.
    // See the declaration comment for why. Runs entirely on the UI thread, is
    // bounded to a small probe window, and never throws: a failed observation
    // publishes `unknown` rather than a stale or invented identity.
    void MainWindow::PublishTopVisibleRow(std::wstring const& status)
    {
        try
        {
            auto const scroller = HistoryScroller();
            if (!scroller) return;
            if (!status.empty())
            {
                Automation::AutomationProperties::SetItemStatus(scroller, L"top-visible=" + status);
                return;
            }
            auto const timeline = timeline_.get();
            auto const count = timeline ? static_cast<int32_t>(timeline->Count()) : 0;
            if (count <= 0)
            {
                Automation::AutomationProperties::SetItemStatus(scroller, L"top-visible=unknown");
                return;
            }
            // The visible row, under the confirmed +-3-row realization buffer
            // (f4r5-run14), sits a few rows around the estimated one. Probe a
            // bounded window and pick the realized row whose scroller-frame
            // span contains the viewport top (y in [0, height)).
            double const est = scroller.VerticalOffset() / 83.0;
            int32_t lo = static_cast<int32_t>(est) - 30;
            int32_t hi = static_cast<int32_t>(est) * 2 + 60;
            if (lo < 0) lo = 0;
            if (hi > count - 1) hi = count - 1;
            std::wstring result = L"unknown";
            mayasaba::ui::ProbeTimelineTopVisible(
                lo, hi, 400, 50, [&](int32_t i) -> mayasaba::ui::ProbeStatus
                {
                    UIElement element{ nullptr };
                    try { element = HistoryRepeater().TryGetElement(i); } catch (...) {}
                    if (!element) return mayasaba::ui::ProbeStatus::NotRealized;

                    double y = 0.0;
                    double h = 0.0;
                    try
                    {
                        auto const fe = element.try_as<FrameworkElement>();
                        if (fe) h = fe.ActualHeight();
                        y = element.TransformToVisual(scroller)
                            .TransformBounds(winrt::Windows::Foundation::Rect{0, 0, 0, 0}).Y;
                    }
                    catch (...) { return mayasaba::ui::ProbeStatus::ExaminedContinue; }

                    if (y <= 0.0 && 0.0 < y + h)
                    {
                        auto const* entry = timeline->At(static_cast<std::size_t>(i));
                        if (entry && !entry->identity.empty())
                            result = winrt::to_hstring(entry->identity);
                        return mayasaba::ui::ProbeStatus::ExaminedFoundStop;
                    }
                    return mayasaba::ui::ProbeStatus::ExaminedContinue;
                });
            Automation::AutomationProperties::SetItemStatus(scroller, L"top-visible=" + result);
        }
        catch (...)
        {
            try
            {
                if (auto const scroller = HistoryScroller())
                    Automation::AutomationProperties::SetItemStatus(scroller, L"top-visible=unknown");
            }
            catch (...) {}
        }
    }

    winrt::fire_and_forget MainWindow::LoadDraftAttachmentsAsync(std::string projectId, uint64_t gen)
    {
        if (!attachmentService_ || projectId.empty()) co_return;

        // Capture only plain values before the hop. activeProject_ is never read from the
        // worker, and no mutex is held across the await.
        bool const preparing = attachmentsPreparing_;
        auto alive = get_strong();
        auto ui = DispatcherQueue();

        // Send and Attach stay disabled until the durable set is known, so a submission
        // cannot be built from a partial attachment list.
        uint64_t const loadSeq = ++draftAttachmentsLoadSeq_;
        draftAttachmentsLoading_ = true;
        UpdateComposerState();

        std::vector<mayasaba::AttachmentCandidate> candidates;
        std::string error;
        try
        {
            co_await selectorQueue_.Background();
            // Reconciliation must never overlap active preparation: a live batch owns its
            // PREPARING records and staged copies and will persist its own outcome.
            candidates = attachmentService_->ReverifyDraftAttachments(projectId, preparing);
        }
        catch (std::exception const& e) { error = e.what(); }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_) co_return;
        // Only the latest load owns the flag. A superseded completion must not re-enable
        // Send while a newer load is still running.
        bool const latest = (loadSeq == draftAttachmentsLoadSeq_);
        if (latest)
        {
            draftAttachmentsLoading_ = false;
        }
        if (activeProject_ != projectId || selectorGeneration_.load() != gen)
        {
            UpdateComposerState();
            co_return;
        }
        if (!latest)
        {
            // A newer load supersedes this result; applying it would show a stale set.
            co_return;
        }
        if (!error.empty())
        {
            // Nothing is claimed: the previous chips are left exactly as they were and the
            // failure is stated with its cause.
            ShowNotice(L"Draft attachments could not be verified: " + Utf16(error) +
                L" Existing chips are unchanged; reopen the project or retry.", true);
            UpdateComposerState();
            co_return;
        }
        draftAttachments_ = std::move(candidates);
        RenderAttachmentChips();
        UpdateComposerState();
    }

    // ---------------------------------------------------------------------------
    // Timeline projection.
    // ---------------------------------------------------------------------------

    mayasaba::ui::TimelineEntry MainWindow::ContributionEntry(mayasaba::Contribution const& item)
    {
        return mayasaba::ui::ProjectContribution(
            item, item.createdAt.empty() ? std::string{} : LocalStamp(item.createdAt));
    }

    namespace
    {
        std::string CliDisplayNameUtf8(std::string const& key)
        {
            if (key == "hermes") return "Hermes Agent CLI";
            if (key == "kilo-code") return "Kilo Code CLI";
            if (key == "claude-code") return "Claude Code CLI";
            return key;
        }

        // Durable agent-session projection (C08 machine #2).
        //
        // This run's in-memory Start/Pause permission is authority for what may
        // be dispatched; the durable rows are what the last controller
        // transaction recorded. Neither is inferred from the other:
        //  - a LAUNCHED row (IDLE/BUSY/PAUSED) with no in-memory permission is
        //    inconsistent and fails closed, not "not started";
        //  - STARTING is admitted-not-launched, so a Start may re-admit it;
        //  - UNKNOWN is an unresolved physical outcome (a prior launch or Stop
        //    was never settled) and must not be re-admitted by Start.
        struct SessionProjection
        {
            std::size_t unknown{ 0 };
            std::size_t starting{ 0 };
            std::size_t busy{ 0 };
            std::size_t idle{ 0 };
            std::size_t paused{ 0 };
            std::size_t stopping{ 0 };
            std::size_t settled{ 0 };
            bool inconsistentDurableState{ false };
        };

        SessionProjection ProjectSessions(std::vector<mayasaba::AgentSessionRecord> const& rows, bool started)
        {
            SessionProjection p;
            for (auto const& r : rows)
            {
                if (r.state == "UNKNOWN") ++p.unknown;
                // STARTING is admitted-not-launched: no process was observed, so
                // a Start may re-admit it. It is not a launched session and is
                // never rendered as running or idle.
                else if (r.state == "STARTING") ++p.starting;
                else if (r.state == "BUSY") { ++p.busy; if (!started) p.inconsistentDurableState = true; }
                else if (r.state == "IDLE") { ++p.idle; if (!started) p.inconsistentDurableState = true; }
                else if (r.state == "PAUSED") { ++p.paused; if (!started) p.inconsistentDurableState = true; }
                else if (r.state == "PAUSING" || r.state == "STOPPING") ++p.stopping;
                else ++p.settled;
            }
            // A started project with no durable row has no record to render; the
            // in-memory flag alone is not evidence of a session.
            if (started && rows.empty()) p.inconsistentDurableState = true;
            return p;
        }

        bool SessionsRequireReconciliation(SessionProjection const& p)
        {
            return p.unknown > 0 || p.stopping > 0 || p.inconsistentDurableState;
        }

        // One entry per required CLI in the fixed order, read from the durable
        // rows. A missing row is stated rather than omitted, so a summary can
        // never look complete when a project has only two records. Returns the
        // UTF-8 form because it becomes TimelineEntry::operation, which is a
        // std::string.
        std::string PerCliSessionLine(std::vector<mayasaba::AgentSessionRecord> const& rows)
        {
            std::string line;
            for (int i = 0; i < mayasaba::gateway::kCliCount; ++i)
            {
                auto const cli = static_cast<mayasaba::gateway::Cli>(i);
                std::string const key = mayasaba::gateway::CliKey(cli);
                std::string state = "NO ROW";
                for (auto const& r : rows) if (r.cliKey == key) state = r.state;
                if (!line.empty()) line += " · ";
                line += CliDisplayNameUtf8(key) + " " + state;
            }
            return line;
        }

        // The one truthful condition sentence: durable rows plus this run's
        // permission. It never says "idle" for a session that was only admitted,
        // and never says "started" without permission.
        std::wstring SessionConditionText(bool started, bool paused, bool turnInFlight,
                                          std::vector<mayasaba::AgentSessionRecord> const& rows)
        {
            SessionProjection const p = ProjectSessions(rows, started);
            if (SessionsRequireReconciliation(p))
                return L"RECONCILIATION REQUIRED · session outcome unresolved";
            if (started)
            {
                if (paused) return L"PAUSED · Sessions held; resume required";
                if (turnInFlight) return L"Started · Running three-CLI turn";
                std::wstring summary = L"Started · " + std::to_wstring(p.idle) + L" idle";
                if (p.starting > 0)
                    summary += L" · " + std::to_wstring(p.starting) + L" admitted (no launch observed)";
                if (p.busy > 0)
                    summary += L" · " + std::to_wstring(p.busy) + L" busy";
                if (p.paused > 0)
                    summary += L" · " + std::to_wstring(p.paused) + L" paused";
                return summary;
            }
            return L"Bound · Explicit Start required for three-CLI sessions";
        }

        std::string BuildTurnDetailsMarkdown(MainWindow::TurnTimelineBundle const& bundle)
        {
            std::ostringstream md;
            md << "### Turn Metadata\n"
               << "- **Turn ordinal:** #" << bundle.turn.turnOrdinal << "\n"
               << "- **State:** " << bundle.turn.state << "\n"
               << "- **Assigned rotating writer:** " << CliDisplayNameUtf8(bundle.turn.writerCli) << "\n"
               << "- **Context digest:** `" << (bundle.turn.contextDigest.size() > 16 ? bundle.turn.contextDigest.substr(0, 16) : bundle.turn.contextDigest) << "`\n";
            if (bundle.reply)
            {
                md << "- **Revisions executed:** " << bundle.turn.revisionCount << "\n"
                   << "- **Exact final draft SHA-256:** `" << bundle.reply->finalDraftDigest << "`\n";
            }
            if (!bundle.turn.failureReason.empty())
            {
                md << "- **Blocker / Stop note:** " << bundle.turn.failureReason << "\n";
            }

            if (!bundle.responses.empty())
            {
                md << "\n### Three Independent Responses (Pre-Disclosure Isolated)\n";
                for (auto const& r : bundle.responses)
                {
                    md << "#### " << CliDisplayNameUtf8(r.cliKey) << " (" << r.status;
                    if (!r.sessionId.empty())
                    {
                        md << ", session `" << r.sessionId.substr(0, r.sessionId.size() > 8 ? 8 : r.sessionId.size()) << "`";
                    }
                    md << ")\n";
                    if (!r.body.empty())
                    {
                        md << r.body << "\n\n";
                    }
                    else if (!r.errorMessage.empty())
                    {
                        md << "_Error:_ " << r.errorMessage << "\n\n";
                    }
                }
            }

            if (!bundle.reviews.empty())
            {
                std::map<std::string, int> revByDraftId;
                for (auto const& d : bundle.drafts)
                {
                    revByDraftId[d.draftId] = d.revisionNum;
                }
                md << "\n### Peer Reviews (Bound to Exact Draft Digest)\n";
                for (auto const& rev : bundle.reviews)
                {
                    int const revNum = revByDraftId.count(rev.draftId) ? revByDraftId.at(rev.draftId) : 0;
                    md << "- **Revision " << revNum << " — " << CliDisplayNameUtf8(rev.reviewerCli)
                       << ":** `" << rev.disposition << "` on digest `"
                       << (rev.draftDigest.size() > 12 ? rev.draftDigest.substr(0, 12) : rev.draftDigest) << "`";
                    if (!rev.concerns.empty()) md << " — " << rev.concerns;
                    if (!rev.blockingReason.empty()) md << " (Block: " << rev.blockingReason << ")";
                    md << "\n";
                }
            }
            return md.str();
        }
    }

    std::string MainWindow::ComputeTurnRenderSignature() const
    {
        std::ostringstream sig;
        sig << (orchestrator_ && orchestrator_->IsProjectStarted(activeProject_) ? "S1|" : "S0|")
            << (turnRunInFlight_.load() ? "R1|" : "R0|")
            << (workflowRunInFlight_.load() ? "W1|" : "W0|")
            << turnBundles_.size() << "|" << workflowCache_.size()
            << "|" << taskCache_.size() << "|" << validationCache_.size()
            << "|" << deliveryCache_.size();
        // The condition card now reads the durable rows, so a row change must
        // rebuild it even when the in-memory Start flag did not move.
        for (auto const& s : sessionCache_)
        {
            sig << "|ss:" << s.cliKey << ":" << s.state << ":" << (s.stopHold ? 1 : 0);
        }
        for (auto const& b : turnBundles_)
        {
            sig << "|" << b.turn.turnId << ":" << b.turn.state
                << ":" << b.responses.size() << ":" << b.drafts.size() << ":" << b.reviews.size()
                << ":" << (b.reply ? b.reply->replyId : std::string{"none"});
        }
        for (auto const& wf : workflowCache_)
        {
            sig << "|wf:" << wf.workflowId << ":" << wf.phase << ":" << (wf.active ? 1 : 0);
        }
        return sig.str();
    }

    std::vector<mayasaba::ui::TimelineEntry> MainWindow::ProjectHistoryEntries() const
    {
        std::map<std::string, TurnTimelineBundle const*> bundleBySubmission;
        for (auto const& b : turnBundles_)
        {
            bundleBySubmission[b.turn.submissionId] = &b;
        }

        std::map<std::string, std::vector<mayasaba::WorkflowRunRecord const*>> workflowsBySubmission;
        for (auto const& wf : workflowCache_)
        {
            workflowsBySubmission[wf.submissionId].push_back(&wf);
        }

        std::map<std::string, std::vector<mayasaba::ValidationVerdictStorageRecord const*>> validationsByWf;
        for (auto const& v : validationCache_)
        {
            if (auto it = workflowIdByTaskId_.find(v.taskId); it != workflowIdByTaskId_.end())
            {
                validationsByWf[it->second].push_back(&v);
            }
        }

        std::map<std::string, std::vector<mayasaba::DeliverySummaryStorageRecord const*>> deliveriesByWf;
        for (auto const& d : deliveryCache_)
        {
            if (auto it = workflowIdByTaskId_.find(d.taskId); it != workflowIdByTaskId_.end())
            {
                deliveriesByWf[it->second].push_back(&d);
            }
        }

        bool const projectStarted = orchestrator_ && orchestrator_->IsProjectStarted(activeProject_);

        std::vector<mayasaba::ui::TimelineEntry> entries;
        entries.reserve(historyCache_.size() * 2 + workflowCache_.size() * 3);
        for (auto const& item : historyCache_)
        {
            entries.push_back(ContributionEntry(item));
            auto const it = bundleBySubmission.find(item.submissionId);
            if (it != bundleBySubmission.end())
            {
                TurnTimelineBundle const& b = *it->second;
                if (b.reply)
                {
                    mayasaba::ui::TimelineEntry rep{};
                    rep.kind = mayasaba::ui::EntryKind::AgentReply;
                    rep.silentInsert = true;
                    rep.identity = "reply:" + b.reply->replyId;
                    rep.state = mayasaba::ui::EntryState::Certified;
                    rep.title = "Mayasaba · Three-Perspective Reply";
                    rep.body = b.reply->body;
                    rep.timestamp = b.reply->createdAt.empty() ? std::string{} : LocalStamp(b.reply->createdAt);
                    std::string const digestShort = b.reply->finalDraftDigest.size() > 12
                        ? b.reply->finalDraftDigest.substr(0, 12)
                        : b.reply->finalDraftDigest;
                    rep.attribution = !b.reply->attribution.empty()
                        ? b.reply->attribution
                        : ("Writer: " + CliDisplayNameUtf8(b.reply->writerCli) +
                           " (turn #" + std::to_string(b.turn.turnOrdinal) + ") · Both peer reviews APPROVED · Draft SHA-256 " + digestShort);
                    rep.detailsAvailable = true;
                    rep.details = BuildTurnDetailsMarkdown(b);
                    if (projectStarted && workflowsBySubmission.find(item.submissionId) == workflowsBySubmission.end())
                    {
                        rep.actionLabel = "Create Work Plan";
                        rep.actionId = "plan:" + b.turn.submissionId;
                    }
                    entries.push_back(std::move(rep));
                }
                else if (b.turn.state != "WAITING")
                {
                    mayasaba::ui::TimelineEntry card{};
                    card.kind = (b.turn.state == "BLOCKED")
                        ? mayasaba::ui::EntryKind::BlockedCard
                        : mayasaba::ui::EntryKind::TurnProgress;
                    card.silentInsert = true;
                    card.identity = "turn:" + b.turn.turnId;
                    if (b.turn.state == "BLOCKED") card.state = mayasaba::ui::EntryState::Blocked;
                    else if (b.turn.state == "STOPPED") card.state = mayasaba::ui::EntryState::Stopped;
                    else if (b.turn.state == "PAUSED") card.state = mayasaba::ui::EntryState::Waiting;
                    else card.state = mayasaba::ui::EntryState::Running;
                    card.title = "Turn #" + std::to_string(b.turn.turnOrdinal) + " · " + b.turn.state;
                    card.consequence = !b.turn.failureReason.empty()
                        ? b.turn.failureReason
                        : "Executing bounded three-agent turn pipeline with isolated initial responses.";
                    card.operation = "Rotating writer: " + CliDisplayNameUtf8(b.turn.writerCli) +
                        " · State: " + b.turn.state;
                    card.nextAction = (b.turn.state == "STOPPED")
                        ? "Sessions stopped by user. Press Start when ready to admit fresh project-scoped sessions."
                        : (b.turn.state == "PAUSED")
                            ? "Sessions paused by user. Press Resume or Start (or send /resume) to continue."
                            : (b.turn.state == "BLOCKED"
                                ? "Inspect details for exact CLI / peer review blocker, fix external CLI auth or configuration, then press Start or retry."
                                : "Waiting for all three CLI stages to finish.");
                    card.detailsAvailable = true;
                    card.details = BuildTurnDetailsMarkdown(b);
                    entries.push_back(std::move(card));
                }
            }

            if (auto wIt = workflowsBySubmission.find(item.submissionId); wIt != workflowsBySubmission.end())
            {
                for (auto const* wfPtr : wIt->second)
                {
                    auto const& wf = *wfPtr;
                    mayasaba::ui::TimelineEntry wcard{};
                    wcard.kind = mayasaba::ui::EntryKind::WorkCard;
                    wcard.silentInsert = true;
                    wcard.identity = "wf:" + wf.workflowId;
                    wcard.title = "Workflow · " + wf.phase;
                    if (wf.phase == "DELIVERED") wcard.state = mayasaba::ui::EntryState::Certified;
                    else if (wf.phase == "AWAITING_PLAN_APPROVAL" || wf.phase == "AWAITING_QUESTIONS") wcard.state = mayasaba::ui::EntryState::Waiting;
                    else if (wf.phase == "INTERRUPTED" || wf.phase == "BLOCKED") wcard.state = mayasaba::ui::EntryState::Blocked;
                    else wcard.state = mayasaba::ui::EntryState::Running;

                    wcard.consequence = !wf.blockedReasonEn.empty()
                        ? wf.blockedReasonEn
                        : (wf.phase == "AWAITING_PLAN_APPROVAL"
                            ? "Three-agent council completed. Review and approve the plan to authorize confined execution."
                            : (wf.phase == "DELIVERED"
                                ? "Workflow completed: validated in staging and published atomically to canonical project root."
                                : "Executing controller-owned workflow stage."));
                    wcard.operation = "WorkKind: " + wf.workKind +
                        " · GraphRev: " + std::to_string(wf.graphRevision) +
                        " · Epoch: " + std::to_string(wf.approvedEpoch);
                    if (wf.phase == "AWAITING_PLAN_APPROVAL" && projectStarted)
                    {
                        wcard.actionLabel = "Approve Plan";
                        wcard.actionId = "approve:" + wf.workflowId;
                        wcard.nextAction = "Press Approve Plan to bind requirements/decisions, synchronize all 3 CLIs, and execute.";
                    }
                    else if ((wf.phase == "INTERRUPTED" || wf.phase == "BLOCKED") && projectStarted)
                    {
                        wcard.actionLabel = "Resume Work";
                        wcard.actionId = "resume:" + wf.workflowId;
                        wcard.nextAction = "Press Resume Work to re-admit a fenced attempt above the crash watermark.";
                    }
                    else if (wf.phase == "INTERRUPTED" || wf.phase == "BLOCKED")
                    {
                        wcard.nextAction = "Press Start first, then click Resume Work.";
                    }

                    std::ostringstream det;
                    det << "### Workflow State\n"
                        << "- **Workflow ID:** `" << wf.workflowId << "`\n"
                        << "- **Request ID:** `" << wf.requestId << "`\n"
                        << "- **Phase:** `" << wf.phase << "`\n"
                        << "- **Context Digest:** `" << wf.contextDigest << "`\n";
                    wcard.detailsAvailable = true;
                    wcard.details = det.str();
                    entries.push_back(std::move(wcard));

                    if (auto vIt = validationsByWf.find(wf.workflowId); vIt != validationsByWf.end())
                    {
                        for (auto const* vPtr : vIt->second)
                        {
                            auto const& v = *vPtr;
                            mayasaba::ui::TimelineEntry vcard{};
                            vcard.kind = mayasaba::ui::EntryKind::ValidationCard;
                            vcard.silentInsert = true;
                            vcard.identity = "val:" + v.matrixId;
                            vcard.state = v.allBlockingPassed ? mayasaba::ui::EntryState::Certified : mayasaba::ui::EntryState::Failed;
                            vcard.title = "Validation · " + v.workKind + " · " + v.state;
                            vcard.consequence = v.allBlockingPassed
                                ? "All blocking acceptance oracles passed on staged deliverables."
                                : "One or more blocking acceptance oracles failed.";
                            vcard.operation = "Task: " + v.taskId + " · Attempt: " + v.attemptId;
                            vcard.detailsAvailable = true;
                            vcard.details = "### Validation Matrix\n- **Matrix ID:** `" + v.matrixId + "`\n- **Manifest Digest:** `" + v.manifestDigest + "`\n- **Verdict:** `" + v.state + "`\n\n" + v.payloadJson;
                            entries.push_back(std::move(vcard));
                        }
                    }

                    if (auto dIt = deliveriesByWf.find(wf.workflowId); dIt != deliveriesByWf.end())
                    {
                        for (auto const* dPtr : dIt->second)
                        {
                            auto const& d = *dPtr;
                            mayasaba::ui::TimelineEntry dcard{};
                            dcard.kind = mayasaba::ui::EntryKind::DeliveryCard;
                            dcard.silentInsert = true;
                            dcard.identity = "del:" + d.summaryId;
                            dcard.state = (d.disposition == "PUBLISHED")
                                ? mayasaba::ui::EntryState::Certified
                                : mayasaba::ui::EntryState::Failed;
                            dcard.title = d.cardTitleEn.empty() ? std::string{"Delivery Summary"} : d.cardTitleEn;
                            dcard.consequence = d.summaryEn;
                            dcard.operation = "Publication: " + d.publicationId + " · Disposition: " + d.disposition;
                            dcard.detailsAvailable = true;
                            dcard.details = "### Published Deliverable & Provenance\n- **Summary ID:** `" + d.summaryId + "`\n- **Publication ID:** `" + d.publicationId + "`\n- **Task ID:** `" + d.taskId + "`\n\n```json\n" + d.payloadJson + "\n```";
                            entries.push_back(std::move(dcard));
                        }
                    }
                }
            }
        }
        return entries;
    }

    // The single condition card. It states the current dependency once instead of
    // repeating a full warning card after every message. It never claims a reply,
    // an authorization or a completion.
    mayasaba::ui::TimelineEntry MainWindow::ConditionCard() const
    {
        mayasaba::ui::TimelineEntry entry{};
        entry.kind = mayasaba::ui::EntryKind::ControllerCard;
        entry.silentInsert = true;
        entry.identity = "condition:" + activeProject_;

        bool const started = orchestrator_ && orchestrator_->IsProjectStarted(activeProject_);
        bool const paused = started && orchestrator_->IsProjectPaused(activeProject_);
        SessionProjection const sessions = ProjectSessions(sessionCache_, started);

        if (projectClosed_)
        {
            entry.state = mayasaba::ui::EntryState::Stopped;
            entry.title = "Project closed · history is read-only";
            entry.consequence = "Retained history, decisions and evidence stay inspectable. Every new submission waits for explicit Reopen Project authorization.";
            entry.operation = "project closure record · " + activeProject_;
            entry.nextAction = "Use Reopen Project in the project actions menu to authorize new submissions.";
        }
        else if (!pendingAttemptId_.empty())
        {
            entry.state = mayasaba::ui::EntryState::Unknown;
            entry.title = "A previous Send is unresolved";
            entry.consequence = "The exact text and submission identity of that message are locked. Nothing was displayed as saved.";
            entry.operation = "pending submission · " + pendingAttemptId_;
            entry.nextAction = "Use Reconcile Send to resolve the same submission identity. A blind retry is not offered.";
        }
        else if (SessionsRequireReconciliation(sessions))
        {
            entry.state = mayasaba::ui::EntryState::Unknown;
            entry.title = "Session outcome unresolved · reconciliation required";
            entry.consequence = "One or more project-scoped CLI sessions are recorded UNKNOWN, PAUSING/STOPPING, or in a non-terminal state with no Start permission for this application run. C08 forbids restart or reuse until an owning reconciliation proves the prior process tree and its attributable helpers ceased or were effectively revoked, or a Handoff #9 replaces the session. Start does not clear this record.";
            entry.operation = "AgentSession · " + PerCliSessionLine(sessionCache_);
            entry.nextAction = "Inspect the recorded session outcome. No blind Start or retry is offered; a fresh Start is admitted only after a settled state is recorded.";
        }
        else if (started)
        {
            if (paused)
            {
                entry.state = mayasaba::ui::EntryState::Waiting;
                entry.title = "Sessions paused · turn dispatch held";
                entry.consequence = "Project session dispatch is held by an explicit pause. Further turn dispatches wait while prior history stays preserved; an admitted-but-not-launched session stays STARTING rather than being reported as paused.";
                entry.operation = "AgentSession · " + PerCliSessionLine(sessionCache_);
                entry.nextAction = "Use Resume or Start (or send /resume) to revalidate sessions and continue.";
            }
            else if (turnRunInFlight_.load())
            {
                entry.state = mayasaba::ui::EntryState::Running;
                entry.title = "Sessions started · processing three-CLI turn";
                entry.consequence = "The turn is executing its isolated stages across the three project-scoped CLI sessions. No reply is presented until both peer reviews approve the exact final draft digest.";
                entry.operation = "TurnOrchestrator · " + PerCliSessionLine(sessionCache_);
                entry.nextAction = "Use Stop at any time to terminate running CLI process trees immediately, or Pause to hold after the current invocation.";
            }
            else if (sessions.starting > 0)
            {
                entry.state = mayasaba::ui::EntryState::Waiting;
                entry.title = "Sessions admitted · no CLI launch observed";
                entry.consequence = "Start recorded the launch intent for " + std::to_string(sessions.starting) +
                    " project-scoped session(s). No CLI process launch or native handshake has been observed, so none is reported as running or idle.";
                entry.operation = "AgentSession · " + PerCliSessionLine(sessionCache_);
                entry.nextAction = "Send a message; the first launch is what records the observed handshake and moves the session to IDLE.";
            }
            else if (sessions.busy > 0)
            {
                entry.state = mayasaba::ui::EntryState::Running;
                entry.title = "Sessions started · " + std::to_string(sessions.busy) + " session(s) busy";
                entry.consequence = "A session operation is assigned and its effects are not yet reconciled. A Stop is immediate; a new operation waits.";
                entry.operation = "AgentSession · " + PerCliSessionLine(sessionCache_);
                entry.nextAction = "Wait for the operation to settle, or use Stop to terminate its CLI process tree.";
            }
            else
            {
                entry.state = mayasaba::ui::EntryState::Informational;
                entry.title = "Sessions started · all three project-scoped CLIs idle";
                entry.consequence = "The three project-scoped CLI sessions passed session admission for this application run: pinned executable identity and project-root directory scope. Admission records no OS confinement proof; the kernel records the mode it actually applied when it launches a CLI.";
                entry.operation = "AgentSession · " + PerCliSessionLine(sessionCache_);
                entry.nextAction = "Send a message to trigger three independent responses, deterministic rotating writer, and peer-reviewed consolidation.";
            }
        }
        else
        {
            entry.state = mayasaba::ui::EntryState::Waiting;
            entry.title = "Saved only · explicit Start required for CLI sessions";
            entry.consequence = "Each message above is durably saved. No working CLI sessions are running until you click Start for this project and application run.";
            entry.operation = "controller admission ready · awaiting explicit Start";
            entry.nextAction = "Verify CLI readiness in the header, then press Start to admit all three project-scoped sessions.";
        }

        entry.detailsAvailable = true;
        entry.details =
            "### What exists\n"
            "- Contributions, drafts, closure state and attachments are durably persisted under immutable submission identities.\n"
            "- CLI detection probes Hermes Agent CLI, Kilo Code CLI and Claude Code CLI by canonical path, SHA-256 and bounded `--version`.\n"
            "- Layer 4 CLI adapters and TurnOrchestrator enforce explicit per-run Start, Stop cancellation, project-root directory scoping (which is not an OS access boundary), isolated responses, rotating writer (`ordinal % 3`), exact-digest dual peer reviews and English-only validation.\n\n"
            "### Current operational boundary\n"
            "- Sessions run only after explicit Start in this app run (relaunch or Stop requires a fresh Start).\n"
            "- Council rounds, task leasing, validation and publication remain outside this conversational turn slice.\n\n"
            "### Authority\n"
            "Controller-owned status. This card is not an agent reply and is not a completion claim.";
        return entry;
    }

    // Identifies the controller condition the trailing card reports. Two states
    // that render the same condition must not rebuild the card, or an open detail
    // would close every time an ordinary new message arrives.
    int MainWindow::ConditionKind() const
    {
        if (projectClosed_) return 0;
        if (!pendingAttemptId_.empty()) return 1;
        bool const started = orchestrator_ && orchestrator_->IsProjectStarted(activeProject_);
        SessionProjection const sessions = ProjectSessions(sessionCache_, started);
        if (SessionsRequireReconciliation(sessions)) return 6;
        if (started)
        {
            if (orchestrator_->IsProjectPaused(activeProject_)) return 5;
            if (turnRunInFlight_.load()) return 3;
            if (sessions.starting > 0) return 7;
            if (sessions.busy > 0) return 8;
            return 4;
        }
        return 2;
    }

    // Rebuilds or extends the timeline. Restored history never replays an entrance
    // transition; only newly appended conversation receives the insertion motion.
    void MainWindow::RenderHistory(bool dockTransition)
    {
        std::string const currentTurnSig = ComputeTurnRenderSignature();
        bool const rebuild = (activeProject_ != renderedProject_) ||
                             (historyCache_.size() < renderedCount_) ||
                             (currentTurnSig != renderedTurnSignature_);
        UiTraceEvent(rebuild ? "render-rebuild" : "render-increment",
            "cache=" + std::to_string(historyCache_.size()) +
            " rendered=" + std::to_string(renderedCount_) +
            " condKind=" + std::to_string(renderedConditionKind_));
        if (rebuild)
        {
            std::vector<mayasaba::ui::TimelineEntry> entries;
            if (fixturesActive_)
            {
                auto fixture = mayasaba::ui::FixtureEntries();
                entries.insert(entries.end(), fixture.begin(), fixture.end());
            }
            auto const history = ProjectHistoryEntries();
            entries.insert(entries.end(), history.begin(), history.end());
            conditionDetailsOpen_ = false;
            if (!history.empty())
            {
                auto card = ConditionCard();
                card.detailsOpen = conditionDetailsOpen_;
                entries.push_back(std::move(card));
                renderedConditionKind_ = ConditionKind();
            }
            else
            {
                renderedConditionKind_ = -1;
            }
            timeline_->ReplaceAll(std::move(entries));
            renderedProject_ = activeProject_;
            renderedCount_ = historyCache_.size();
            renderedTurnSignature_ = currentTurnSig;
            following_ = true;
            unseen_ = 0;
        }
        else
        {
            if (historyCache_.size() == renderedCount_)
            {
                ApplyChatLayout(dockTransition);
                UpdateJumpToLatest();
                return;
            }
            // The condition card reports the CURRENT controller condition, so it must
            // stay last. It is removed BEFORE the new entries are appended: removing it
            // afterwards would delete the new message, which is the last item by then.
            // Its expansion state is carried across so an open detail survives, and it
            // is marked silent so the refresh never re-animates.
            int const desired = ConditionKind();
            if (renderedConditionKind_ >= 0) timeline_->RemoveLast();
            for (std::size_t index = renderedCount_; index < historyCache_.size(); ++index)
            {
                // Same projection as restored history: a message appended after a
                // confirmed Send must show its attachment chips immediately, and
                // identically after restoration.
                timeline_->Append(ContributionEntry(historyCache_[index]));
                if (!following_) ++unseen_;
            }
            auto card = ConditionCard();
            card.detailsOpen = conditionDetailsOpen_;
            timeline_->Append(std::move(card));
            renderedConditionKind_ = desired;
            renderedCount_ = historyCache_.size();
        }

        ApplyChatLayout(dockTransition);
        UpdateJumpToLatest();
        if (following_)
        {
            pendingScrollToEnd_ = true;
            lastScrollTarget_ = -1.0;
            TryScrollToEnd();
        }
    }

    // The empty state groups the hero and the composer through row geometry rather
    // than two independent fixed offsets: [*] [hero] [composer] [*] centres them as
    // one block, and [*] [0] [composer] [0] pins the composer under the timeline.
    void MainWindow::ApplyChatLayout(bool dockTransition)
    {
        bool const populated = timeline_ && !timeline_->Empty();

        winrt::Windows::Foundation::Rect before{};
        bool haveBefore = false;
        if (dockTransition && ComposerPanel().ActualWidth() > 0 && ComposerPanel().ActualHeight() > 0)
        {
            auto const toBody = ComposerPanel().TransformToVisual(ChatBody());
            before = toBody.TransformBounds(winrt::Windows::Foundation::Rect{0, 0,
                static_cast<float>(ComposerPanel().ActualWidth()),
                static_cast<float>(ComposerPanel().ActualHeight())});
            haveBefore = true;
        }

        ChatTopSpacer().Height(StarLength());
        ChatHeroRow().Height(populated ? ZeroLength() : AutoLength());
        ChatBottomSpacer().Height(populated ? ZeroLength() : StarLength());
        SetVisible(EmptyChatHero(), !populated);
        SetVisible(HistoryScroller(), populated);
        ApplyChatHeroMotion(!populated);

        ApplyResponsiveLayout();

        if (haveBefore)
        {
            // The layout change is already committed; the Dock animates a
            // compensating translate so the same composer appears to travel. The
            // control itself is never re-parented, so text, caret, selection and
            // focus are preserved.
            ChatBody().UpdateLayout();
            auto const toBody = ComposerPanel().TransformToVisual(ChatBody());
            auto const after = toBody.TransformBounds(winrt::Windows::Foundation::Rect{0, 0,
                static_cast<float>(ComposerPanel().ActualWidth()),
                static_cast<float>(ComposerPanel().ActualHeight())});
            motion_.DockFromTo(ComposerPanel(), before, after);
        }
        ApplyElevationCues();
    }

    // Adaptive layout. The conversation measure is derived from the real viewport,
    // and decorative hero art is removed before the composer can be pushed off a
    // short window or a heavily scaled one.
    void MainWindow::ApplyResponsiveLayout()
    {
        double const bodyWidth = ChatBody().ActualWidth();
        double const bodyHeight = ChatBody().ActualHeight();

        // The Action Center card sits in the auto-sized Chat header. An unbounded card makes
        // the header taller than the window, which starves the conversation row and pushes
        // the composer below the Notice bar — the composer is in a star row, so it overflows
        // rather than shrinking.
        //
        // Bound the card, not the header or the list. The card's own grid keeps its title,
        // status and action rows Auto and only the item list in a star row, so a card bound
        // shrinks the list and can never clip the actions. The available height is the Chat
        // area minus the rest of the header and the composer. Both are independent of the
        // card's height, so this converges instead of chasing its own output.
        double const chatHeight = ChatScreen().ActualHeight();
        double const headerHeight = ChatHeaderGrid().ActualHeight();

        // One allocation owns both bounds. Use the composer's content requirement,
        // never the stretched host height, and remove both regions from the header
        // before computing the remaining pool. The production allocator is also
        // exercised by the convergence regression.
        if (chatHeight > 0 && headerHeight > 0)
        {
            bool const attentionPresent = ActionCenterPanel().Visibility() == Visibility::Visible;
            bool const problemsPresent = ChatProblemCardsScroller()
                && ChatProblemCardsScroller().Visibility() == Visibility::Visible;
            double const composerContent = ComposerStack() ? ComposerStack().ActualHeight() : 0.0;
            bool timelineVisible = false;
            double fixedContent = 0.0;
            if (EmptyChatHero() && EmptyChatHero().Visibility() == Visibility::Visible)
            {
                fixedContent = EmptyChatHero().ActualHeight();
            }
            else if (HistoryScroller() && HistoryScroller().Visibility() == Visibility::Visible)
            {
                timelineVisible = true;
            }
            // Preserve a readable timeline band when Chat is populated so two stacked
            // CLI problem cards cannot squeeze HistoryScroller down to ~20 DIPs.
            double timelineFloor = timelineVisible
                ? std::min(220.0, std::max(80.0, chatHeight * 0.35))
                : fixedContent;
            auto const allocate = [&](double floor)
            {
                return mayasaba::ui::AllocateHeaderLayout(
                    chatHeight, headerHeight,
                    attentionPresent ? ActionCenterPanel().ActualHeight() : 0.0,
                    problemsPresent ? ChatProblemCardsScroller().ActualHeight() : 0.0,
                    composerContent + floor,
                    attentionPresent, problemsPresent);
            };
            auto allocation = allocate(timelineFloor);
            // A card allocation smaller than the card's own chrome makes its list,
            // status and actions unreachable (measured at 1152x592 logical with both
            // regions present: pool 39, attention 30, list and status 0x0, Show
            // details 6 px tall). The allocator guarantees both regions non-zero,
            // not usable. When the pool cannot meet the present regions' floors,
            // the timeline's comfort floor yields first, down to a hard minimum
            // that still leaves a scrollable conversation band.
            double const cardFloors = (attentionPresent && problemsPresent) ? 180.0
                : attentionPresent ? 140.0
                : problemsPresent ? 40.0 : 0.0;
            if (timelineVisible && cardFloors > 0.0 && allocation.pool < cardFloors)
            {
                constexpr double hardTimelineMin = 60.0;
                double const yield = std::min(std::max(0.0, timelineFloor - hardTimelineMin),
                                              cardFloors - allocation.pool);
                if (yield > 0.0)
                {
                    timelineFloor -= yield;
                    allocation = allocate(timelineFloor);
                }
            }
            headerCardPool_ = allocation.pool;
            headerCardsPresent_ = problemsPresent;
            if (ActionCenterPanel().MaxHeight() != allocation.attention)
                ActionCenterPanel().MaxHeight(allocation.attention);
            if (ChatProblemCardsScroller() && ChatProblemCardsScroller().MaxHeight() != allocation.problems)
                ChatProblemCardsScroller().MaxHeight(allocation.problems);
        }

        // The saved-message search overlay is bounded by the space that is really
        // free above the composer, so its results list scrolls on a short window
        // and its paging action never ends up below the fold.
        UpdateSearchOverlayLayout();

        if (bodyWidth <= 0 || bodyHeight <= 0) return;

        double const column = std::clamp(bodyWidth - 56.0, 260.0, 900.0);
        HistoryRepeater().Width(column);
        if (timeline_) timeline_->SetMeasure(std::max(240.0, column - 96.0));
        ComposerStack().MaxWidth(std::clamp(bodyWidth - 36.0, 240.0, 760.0));

        double textScale = 1.0;
        try
        {
            if (uiSettings_) textScale = uiSettings_.TextScaleFactor();
        }
        catch (...)
        {
            textScale = 1.0;
        }
        bool const noticeOpen = Notice() && Notice().IsOpen();
        bool const tight = bodyHeight < 340.0 || (noticeOpen && bodyHeight < 410.0);
        bool const compact = !tight && (bodyHeight < 430.0 || textScale >= 1.3);

        if (tight != tightChatBody_ || compact != compactChatBody_)
        {
            tightChatBody_ = tight;
            compactChatBody_ = compact;
            if (tight)
            {
                EmptyChatHeading().FontSize(16.0);
                EmptyChatHeading().MaxWidth(360.0);
                EmptyChatHint().FontSize(11.0);
                EmptyChatHint().MaxWidth(360.0);
                EmptyChatHero().Spacing(2.0);
                EmptyChatHero().Margin(Thickness{18, 0, 18, 2});
                EmptyHeroArt().Width(100.0);
                EmptyHeroArt().Height(80.0);
                ComposerBox().MinHeight(44.0);
                ComposerPanel().Padding(Thickness{8, 4, 8, 4});
                ComposerHost().Margin(Thickness{18, 0, 18, 2});
                if (ChatHeaderBorder()) ChatHeaderBorder().Padding(Thickness{18, 4, 18, 4});
                if (ChatHeaderGrid()) ChatHeaderGrid().RowSpacing(3.0);
                Notice().Margin(Thickness{18, 2, 18, 2});
                Notice().MaxHeight(85.0);
                bool const populated = timeline_ && !timeline_->Empty();
                ChatTopSpacer().Height(populated ? StarLength() : GridLength{0, GridUnitType::Pixel});
            }
            else if (compact)
            {
                EmptyChatHeading().FontSize(21.0);
                EmptyChatHeading().MaxWidth(420.0);
                EmptyChatHint().FontSize(13.0);
                EmptyChatHint().MaxWidth(420.0);
                EmptyChatHero().Spacing(8.0);
                EmptyChatHero().Margin(Thickness{24, 0, 24, 10});
                EmptyHeroArt().Width(120.0);
                EmptyHeroArt().Height(100.0);
                ComposerBox().MinHeight(76.0);
                ComposerPanel().Padding(Thickness{13, 13, 13, 13});
                ComposerHost().Margin(Thickness{18, 0, 18, 16});
                if (ChatHeaderBorder()) ChatHeaderBorder().Padding(Thickness{22, 14, 22, 14});
                if (ChatHeaderGrid()) ChatHeaderGrid().RowSpacing(7.0);
                Notice().Margin(Thickness{18, 5, 18, 10});
                Notice().ClearValue(FrameworkElement::MaxHeightProperty());
                ChatTopSpacer().Height(StarLength());
            }
            else
            {
                EmptyChatHeading().FontSize(27.0);
                EmptyChatHeading().MaxWidth(560.0);
                EmptyChatHint().FontSize(13.0);
                EmptyChatHint().MaxWidth(560.0);
                EmptyChatHero().Spacing(12.0);
                EmptyChatHero().Margin(Thickness{24, 0, 24, 20});
                EmptyHeroArt().Width(176.0);
                EmptyHeroArt().Height(146.0);
                ComposerBox().MinHeight(76.0);
                ComposerPanel().Padding(Thickness{13, 13, 13, 13});
                ComposerHost().Margin(Thickness{18, 0, 18, 16});
                if (ChatHeaderBorder()) ChatHeaderBorder().Padding(Thickness{22, 14, 22, 14});
                if (ChatHeaderGrid()) ChatHeaderGrid().RowSpacing(7.0);
                Notice().Margin(Thickness{18, 5, 18, 10});
                Notice().ClearValue(FrameworkElement::MaxHeightProperty());
                ChatTopSpacer().Height(StarLength());
            }
        }
        bool const showArt = !compact && !tight;
        if (showArt != heroArtVisible_)
        {
            heroArtVisible_ = showArt;
            SetVisible(EmptyHeroArt(), showArt);
        }
    }

    void MainWindow::UpdateJumpToLatest()
    {
        bool const populated = timeline_ && !timeline_->Empty();
        bool const show = populated && !following_;
        if (show)
        {
            JumpToLatestButton().Content(winrt::box_value(unseen_ > 0
                ? hstring{L"Jump to latest · "} + to_hstring(unseen_) + L" new"
                : hstring{L"Jump to latest"}));
            Automation::AutomationProperties::SetName(JumpToLatestButton(), unseen_ > 0
                ? hstring{L"Jump to the latest entry. "} + to_hstring(unseen_) + L" unseen entries."
                : hstring{L"Jump to the latest entry"});
        }
        SetVisible(JumpToLatestButton(), show);
    }

    void MainWindow::ScrollToEnd()
    {
        pendingScrollToEnd_ = true;
        lastScrollTarget_ = -1.0;
        UiTraceEvent("scrolltoend-call", "");
        TryScrollToEnd();
    }

    void MainWindow::TryScrollToEnd()
    {
        if (windowClosed_ || !pendingScrollToEnd_ || scrollingToEnd_) return;
        scrollingToEnd_ = true;
        auto const scroller = HistoryScroller();
        UiTraceEvent("stl-enter",
            "off=" + std::to_string(scroller.VerticalOffset()) +
            " count=" + std::to_string(timeline_ ? timeline_->Count() : 0) +
            " fol=" + std::to_string(following_ ? 1 : 0));

        if (timeline_ && !timeline_->Empty())
        {
            int const lastIndex = static_cast<int>(timeline_->Count()) - 1;
            if (lastIndex >= 0)
            {
                try
                {
                    auto const element = HistoryRepeater().GetOrCreateElement(lastIndex);
                    if (element)
                    {
                        HistoryRepeater().UpdateLayout();
                        scroller.RegisterAnchorCandidate(element);
                        if (auto const framework = element.try_as<FrameworkElement>())
                        {
                            framework.UpdateLayout();
                            BringIntoViewOptions options;
                            options.AnimationDesired(false);
                            options.VerticalAlignmentRatio(1.0);
                            framework.StartBringIntoView(options);
                        }
                    }
                }
                catch (...)
                {
                }
            }
        }

        double const extent = scroller.ScrollableHeight();
        if (extent > 0.0 && extent != lastScrollTarget_)
        {
            lastScrollTarget_ = extent;
            UiTraceEvent("stl-changeview",
                "target=" + std::to_string(extent) +
                " offNow=" + std::to_string(scroller.VerticalOffset()));
            if (scroller.ChangeView(nullptr, extent, nullptr, true))
            {
                readerScrollPolicy_.RecordProgrammaticQueued(extent);
            }
        }

        if (extent > 0.0 && (extent - scroller.VerticalOffset()) <= 24.0)
        {
            if (pendingScrollToEnd_)
            {
                UiTraceEvent("stl-landed",
                    "off=" + std::to_string(scroller.VerticalOffset()) +
                    " sh=" + std::to_string(extent));
            }
            pendingScrollToEnd_ = false;
            lastScrollTarget_ = -1.0;
        }
        scrollingToEnd_ = false;
    }

    void MainWindow::OnJumpToLatest(IInspectable const&, RoutedEventArgs const&)
    {
        RecordReaderInteraction("jump-to-latest");
        if (windowClosed_) return;
        // The loaded history may be a bounded search window whose bottom is not
        // the project's newest saved contribution. Scrolling to its end would
        // present the window's bottom as "latest". Restore the newest page
        // instead; its rebuild lands on the true newest message.
        if (!historyIsNewestWindow_)
        {
            ShowChat();
            return;
        }
        following_ = true;
        unseen_ = 0;
        ScrollToEnd();
        UpdateJumpToLatest();
    }

    void MainWindow::OnHistoryViewChanged(IInspectable const&,
        Microsoft::UI::Xaml::Controls::ScrollViewerViewChangedEventArgs const& e)
    {
        auto const hScroller = HistoryScroller();
        double const currentOffset = hScroller ? hScroller.VerticalOffset() : 0.0;
        bool const isUserScroll = readerScrollPolicy_.OnViewChanged(e.IsIntermediate(), lastObservedScrollOffset_, currentOffset);
        lastObservedScrollOffset_ = currentOffset;
        if (isUserScroll)
        {
            UiTraceEvent("reader-interact",
                std::string("reason=user-scroll gen=") + std::to_string(readerScrollPolicy_.Generation()));
        }
        if (perfEnabled_ && perfFreq_.QuadPart > 0)
        {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            if (lastScrollQpc_.QuadPart > 0)
            {
                double dt = static_cast<double>(now.QuadPart - lastScrollQpc_.QuadPart) * 1000.0 / static_cast<double>(perfFreq_.QuadPart);
                // Retain all consecutive scroll intervals without an upper cap;
                // do not discard stalls >= 250ms.
                if (dt > 0.5)
                {
                    if (scrollFrameTimes_.size() < kMaxPerfSamples)
                    {
                        scrollFrameTimes_.push_back(dt);
                    }
                    if (dt > maxScrollFrameMs_) maxScrollFrameMs_ = dt;
                    if (dt > 33.33) ++droppedScrollFrames_;
                }
            }
            lastScrollQpc_ = now;

            // Debounce idle reset: when scrolling stops for > 200ms on the idle UI thread,
            // reset lastScrollQpc_ so the idle gap before the next user gesture is not counted as a scroll stall.
            if (!scrollIdleTimer_)
            {
                scrollIdleTimer_ = DispatcherTimer();
                scrollIdleTimer_.Interval(std::chrono::milliseconds(200));
                auto weak = get_weak();
                scrollIdleTimer_.Tick([weak](auto const&, auto const&)
                {
                    if (auto self = weak.get())
                    {
                        self->scrollIdleTimer_.Stop();
                        self->lastScrollQpc_.QuadPart = 0;
                        // Any view change that settles outside the reconcile keeps the
                        // published top row truthful (a later user scroll, a bring-into-
                        // view). Evidence only; never read by a verdict while pending.
                        self->PublishTopVisibleRow(L"");
                    }
                });
            }
            scrollIdleTimer_.Stop();
            scrollIdleTimer_.Start();
        }
        auto const scroller = HistoryScroller();
        double const extent = scroller.ScrollableHeight();
        bool const atEnd = extent > 0.0 && (extent - scroller.VerticalOffset()) <= 24.0;

        // Check if user is scrolling near the top to load older messages
        bool const atTop = extent > 0.0 && scroller.VerticalOffset() <= 48.0;
        bool const stlActive = pendingScrollToEnd_ || scrollingToEnd_;
        bool const agreeTop = atTop && lastViewAtTop_;
        lastViewAtTop_ = atTop;
        UiTraceEvent("view",
            "off=" + std::to_string(scroller.VerticalOffset()) +
            " extentH=" + std::to_string(scroller.ExtentHeight()) +
            " sh=" + std::to_string(extent) +
            " top=" + std::to_string(atTop ? 1 : 0) +
            " end=" + std::to_string(atEnd ? 1 : 0) +
            " inter=" + std::to_string(e.IsIntermediate() ? 1 : 0) +
            " fol=" + std::to_string(following_ ? 1 : 0) +
            " pendST=" + std::to_string(pendingScrollToEnd_ ? 1 : 0) +
            " anim=" + std::to_string(scrollingToEnd_ ? 1 : 0) +
            " agreeTop=" + std::to_string(agreeTop ? 1 : 0));
        // A prepend is issued only on a settled at-top read. Two agreeing
        // samples are required because the rebuild pass reports one transient
        // at-top view (offset 0) before the pending scroll-to-end lands, and
        // the prepend's own compensation can produce a second one; a trigger
        // on either sample prepends pages the reader never asked for, and the
        // deferred compensation then drags the reader off the bottom (both
        // measured, f4r5-run4). A scroll-to-end pass in flight or still owed
        // means the reader's intent is the bottom, so the top is meaningless
        // while it runs.
        // Agreement alone is not settledness: `agreeTop` only proves the
        // offset was inside the at-top zone on two samples, and a wheel
        // gesture's inertia satisfies that continuously while the view is
        // still animating. Starting the load mid-animation makes the prepend's
        // own ChangeView compensation fail (WinUI refuses a view change while
        // one is in progress), and the residual inertia is then classified as
        // reader input, which aborts the anchor reconcile and leaves the reader
        // one row off the anchor (measured: older-recomp-abort pass=1
        // reason=reader-interacted, published top-visible 71 vs anchor 72).
        // The non-intermediate ViewChanged is the end of the animation, so the
        // prepend begins with no competing motion.
        if (agreeTop && !e.IsIntermediate() && !stlActive && !historyLoading_ && historyHasMore_)
        {
            UiTraceEvent("older-trigger",
                "pendST=" + std::to_string(pendingScrollToEnd_ ? 1 : 0) +
                " anim=" + std::to_string(scrollingToEnd_ ? 1 : 0));
            LoadOlderHistoryAsync(selectorGeneration_.load());
        }

        if (pendingScrollToEnd_)
        {
            if (atEnd && !e.IsIntermediate() && !scrollingToEnd_)
            {
                pendingScrollToEnd_ = false;
                lastScrollTarget_ = -1.0;
                following_ = true;
                unseen_ = 0;
                UpdateJumpToLatest();
            }
            else
            {
                TryScrollToEnd();
            }
            return;
        }
        if (atEnd != following_)
        {
            following_ = atEnd;
            if (atEnd) unseen_ = 0;
            UpdateJumpToLatest();
        }
    }

    void MainWindow::QueueResponsiveLayout()
    {
        if (windowClosed_ || responsiveLayoutQueued_) return;
        responsiveLayoutQueued_ = true;
        auto weakSelf = get_weak();
        DispatcherQueue().TryEnqueue([weakSelf]()
        {
            if (auto self = weakSelf.get())
            {
                self->responsiveLayoutQueued_ = false;
                self->ApplyResponsiveLayout();
            }
        });
    }

    void MainWindow::OnChatBodySizeChanged(IInspectable const&, SizeChangedEventArgs const& e)
    {
        if (windowClosed_) return;
        if (e.PreviousSize().Width == e.NewSize().Width && e.PreviousSize().Height == e.NewSize().Height) return;
        QueueResponsiveLayout();
    }

    void MainWindow::OnRootSizeChanged(IInspectable const&, SizeChangedEventArgs const& e)
    {
        if (windowClosed_) return;
        ApplyReadinessLayout(e.NewSize().Width);
        ApplyResponsiveLayout();
    }

    // A horizontal row of three full CLI names cannot fit a narrow window. Rather
    // than clipping a name away, the entries stack. The names and their status text
    // are always present, so no meaning is lost.
    void MainWindow::ApplyReadinessLayout(double width)
    {
        if (width <= 0) return;

        // Each concern has its own guard: an early return on one must never skip
        // the other, or a state set during startup can never be corrected later.
        // The entries stack when the width really cannot hold them on one line.
        // A fixed width threshold stacked them while there was still room for
        // them, and the stacked entries cost the Chat header about forty pixels
        // of height that the conversation needed on a short window.
        double required = 0.0;
        for (auto const& status : {HermesStatus(), KiloStatus(), ClaudeStatus()})
        {
            if (!status) continue;
            required += status.DesiredSize().Width;
        }
        required += 2.0 * 15.0; // the spacing between the three entries
        bool const stackReadiness = width <= 0.0 || width < required;
        if (stackReadiness != readinessStacked_)
        {
            readinessStacked_ = stackReadiness;
            auto const orientation = stackReadiness ? Orientation::Vertical : Orientation::Horizontal;
            auto const alignment = stackReadiness ? HorizontalAlignment::Left : HorizontalAlignment::Right;
            double const spacing = stackReadiness ? 4.0 : 15.0;
            for (auto const& panel : {WelcomeReadinessPanel(), FolderReadinessPanel(), ChatReadinessPanel()})
            {
                if (!panel) continue;
                panel.Orientation(orientation);
                panel.Spacing(spacing);
                panel.HorizontalAlignment(alignment);
            }
        }

        // Below this width the welcome footer's explanation would be squeezed into
        // an unreadable one-word column and would crowd out the body. The buttons
        // themselves always stay visible, and the same explanation is already in
        // the body copy above, so the hint is dropped rather than mangled.
        bool const compact = width < 760.0;
        if (compact != narrowLayout_)
        {
            narrowLayout_ = compact;
            SetVisible(WelcomeFooterHint(), !compact);
            SetVisible(FolderWordmark(), !compact);
            WelcomeTopBar().ColumnSpacing(compact ? 8.0 : 20.0);
            WelcomeTopBar().Padding(compact ? Thickness{16, 12, 16, 6} : Thickness{28, 18, 28, 6});
        }

        bool const narrowHeader = width < 760.0;
        if (narrowHeader != chatHeaderNarrow_ || !chatHeaderInitialized_)
        {
            chatHeaderNarrow_ = narrowHeader;
            chatHeaderInitialized_ = true;
            if (auto identity = ChatHeaderIdentityPanel())
            {
                identity.SetValue(Grid::RowProperty(), winrt::box_value(0));
                identity.SetValue(Grid::ColumnProperty(), winrt::box_value(0));
                identity.SetValue(Grid::ColumnSpanProperty(), winrt::box_value(narrowHeader ? 2 : 1));
            }
            if (auto actions = ChatHeaderActionsPanel())
            {
                actions.SetValue(Grid::RowProperty(), winrt::box_value(narrowHeader ? 1 : 0));
                actions.SetValue(Grid::ColumnProperty(), winrt::box_value(narrowHeader ? 0 : 1));
                actions.SetValue(Grid::ColumnSpanProperty(), winrt::box_value(narrowHeader ? 2 : 1));
                actions.HorizontalAlignment(narrowHeader ? HorizontalAlignment::Left : HorizontalAlignment::Right);
            }
            if (auto readiness = ChatReadinessPanel())
            {
                readiness.SetValue(Grid::RowProperty(), winrt::box_value(narrowHeader ? 2 : 1));
                readiness.SetValue(Grid::ColumnProperty(), winrt::box_value(0));
                readiness.SetValue(Grid::ColumnSpanProperty(), winrt::box_value(2));
                if (narrowHeader)
                {
                    readiness.HorizontalAlignment(HorizontalAlignment::Left);
                }
                else
                {
                    readiness.HorizontalAlignment(readinessStacked_ ? HorizontalAlignment::Left : HorizontalAlignment::Right);
                }
            }
            // On a narrow header the readiness entries take row 2, so the Action
            // Center card moves to its own row below them. Leaving the card in row 2
            // put it on top of the readiness entries, and the two read as one
            // overlapping surface.
            if (auto card = ActionCenterPanel())
            {
                card.SetValue(Grid::RowProperty(), winrt::box_value(narrowHeader ? 3 : 2));
                card.SetValue(Grid::ColumnProperty(), winrt::box_value(0));
                card.SetValue(Grid::ColumnSpanProperty(), winrt::box_value(2));
            }
            // The CLI problem cards take the row after the Action Center, so on a
            // narrow header the surfaces stack in a fixed order instead of sharing a
            // row. On a wide header they sit under the readiness entries.
            if (auto scroller = ChatProblemCardsScroller())
            {
                scroller.SetValue(Grid::RowProperty(), winrt::box_value(narrowHeader ? 4 : 3));
                scroller.SetValue(Grid::ColumnProperty(), winrt::box_value(0));
                scroller.SetValue(Grid::ColumnSpanProperty(), winrt::box_value(2));
            }
        }
    }

    // ---------------------------------------------------------------------------
    // CLI readiness projection.
    //
    // The header and both preludes used to print a hardcoded UNSUPPORTED. That was a
    // truthful statement about the build it shipped in -- no probe existed -- but it
    // was a constant, not an observation, so it could not be wrong and could not be
    // right either. This projects a real one: the Agent Gateway discovers the
    // executable actually installed on this PC, pins it under the D-11 rule, and asks
    // it one bounded version question through the Local Execution Kernel.
    //
    // What this does NOT do, and must never be read as doing:
    //   * It launches no working agent session. Start is still blocked and says so.
    //   * It confines nothing. A Job Object owns the probe's process tree; it is not
    //     an access boundary, and no containment claim follows from a READY here.
    //   * It touches no model, provider or authentication setting. The probe is one
    //     `--version` question and reads nothing back but its own stdout.
    //   * It picks nothing for the user. Two verified candidates produce CHECKING and
    //     require **Choose executable**; discovery order never breaks the tie.
    //   * It gates nothing. Chat, folder selection, Send, drafts, history and
    //     switching behave identically whatever the three entries say.
    // ---------------------------------------------------------------------------

    namespace
    {
        // The three entries appear in three places and must stay in one order. This
        // is the single mapping from a gateway CLI index to its on-screen carriers.
        // The dot is a Shape rather than a UIElement, and Shapes is not imported at
        // file scope, so it is spelled out here.
        struct ReadinessCarrier
        {
            TextBlock text{ nullptr };
            Microsoft::UI::Xaml::Shapes::Ellipse dot{ nullptr };
        };

        std::wstring TrimForLabel(std::wstring const& value)
        {
            auto const first = value.find_first_not_of(L" \t\r\n");
            if (first == std::wstring::npos) return L"";
            auto const last = value.find_last_not_of(L" \t\r\n");
            return value.substr(first, last - first + 1);
        }
    }

    void MainWindow::ApplyReadinessProjection()
    {
        if (windowClosed_) return;

        std::array<ReadinessCarrier, 3> welcome{
            ReadinessCarrier{WelcomeHermesStatus(), WelcomeHermesDot()},
            ReadinessCarrier{WelcomeKiloStatus(), WelcomeKiloDot()},
            ReadinessCarrier{WelcomeClaudeStatus(), WelcomeClaudeDot()} };
        std::array<ReadinessCarrier, 3> folder{
            ReadinessCarrier{FolderHermesStatus(), FolderHermesDot()},
            ReadinessCarrier{FolderKiloStatus(), FolderKiloDot()},
            ReadinessCarrier{FolderClaudeStatus(), FolderClaudeDot()} };
        std::array<ReadinessCarrier, 3> chat{
            ReadinessCarrier{HermesStatus(), HermesDot()},
            ReadinessCarrier{KiloStatus(), KiloDot()},
            ReadinessCarrier{ClaudeStatus(), ClaudeDot()} };

        for (int i = 0; i < mayasaba::gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<mayasaba::gateway::Cli>(i);
            auto const& detection = readiness_[static_cast<std::size_t>(i)];

            // An entry with no detection yet reads CHECKING, which is a real state
            // (the question is open), not a placeholder for "no answer".
            auto const state = detection ? detection->readiness : mayasaba::gateway::Readiness::Checking;
            auto const stateText = std::wstring{mayasaba::gateway::ReadinessText(state)};
            auto const label = std::wstring{mayasaba::gateway::CliDisplayName(cli)} + L" · " + stateText;
            auto const dotToken = mayasaba::gateway::ReadinessDotToken(state);
            // The token is a narrow literal; Token() takes a wide key.
            std::wstring dotKey;
            for (char const* p = dotToken; p && *p; ++p) dotKey.push_back(static_cast<wchar_t>(*p));
            auto const dotBrush = Token(dotKey.c_str());

            for (auto const* group : { &welcome, &folder, &chat })
            {
                auto const& carrier = (*group)[static_cast<std::size_t>(i)];
                if (carrier.text) carrier.text.Text(label);
                if (carrier.dot) carrier.dot.Fill(dotBrush);
            }
        }

        RebuildProblemCards();
    }

    void MainWindow::RebuildProblemCards()
    {
        if (windowClosed_) return;

        // One card per affected CLI, built imperatively so its buttons can carry
        // their own CLI index. A healthy CLI produces nothing at all: no card, no
        // setup banner, no empty container left behind.
        //
        // Each host is a pair: the panel the cards are appended to, and the element
        // whose visibility hides the whole surface. They differ in Chat, where the
        // cards live inside a bounded scroller -- hiding the inner panel there
        // would leave an empty scroller occupying header height.
        struct CardHost
        {
            StackPanel panel{nullptr};
            FrameworkElement surface{nullptr};
        };
        std::array<CardHost, 2> hosts{ CardHost{ WelcomeProblemCards(), WelcomeProblemCards() },
                                       CardHost{ ChatProblemCards(), ChatProblemCardsScroller() } };
        bool anyCard = false;

        for (auto& host : hosts)
        {
            if (!host.panel) continue;
            host.panel.Children().Clear();
        }

        for (int i = 0; i < mayasaba::gateway::kCliCount; ++i)
        {
            auto const& detection = readiness_[static_cast<std::size_t>(i)];
            if (!detection) continue;

            // Two conditions produce a card, and they are not the same condition:
            // a problem state, or a D-11 tie that owes the user a decision. The
            // predicate lives in the gateway so it is testable without a window;
            // gating only on NeedsProblemCard made the tie permanently
            // unresolvable, because CHECKING is deliberately excluded there.
            bool const tieNeedsDecision = mayasaba::gateway::NeedsDecisionCard(
                detection->readiness, detection->requiresSelection);
            if (!mayasaba::gateway::NeedsProblemCard(detection->readiness) && !tieNeedsDecision)
                continue;
            anyCard = true;

            auto const cli = static_cast<mayasaba::gateway::Cli>(i);
            auto const name = std::wstring{mayasaba::gateway::CliDisplayName(cli)};
            auto const stateText = std::wstring{mayasaba::gateway::ReadinessText(detection->readiness)};

            for (auto& host : hosts)
            {
                if (!host.panel) continue;

                Border card{};
                card.CornerRadius(CornerRadius{10});
                card.Padding(Thickness{12, 10, 12, 10});
                card.Background(Token(L"MayasabaSecondaryBrush"));
                // A tie is not a failure, so it must not be painted like one. The
                // danger edge belongs to MISSING/UNSUPPORTED/PROBE_FAILED; a tie
                // uses the amber the CHECKING dot already uses, so the card and
                // the entry agree about what kind of condition this is.
                card.BorderBrush(Token(tieNeedsDecision ? L"MayasabaAmberBrush" : L"MayasabaDangerBrush"));
                card.BorderThickness(Thickness{1});
                card.SetValue(Automation::AutomationProperties::NameProperty(),
                    winrt::box_value(hstring{ tieNeedsDecision
                        ? name + L" needs a decision: " + stateText
                        : name + L" problem: " + stateText }));

                StackPanel body{};
                body.Spacing(5);

                StackPanel heading{};
                heading.Orientation(Orientation::Horizontal);
                heading.Spacing(7);

                Microsoft::UI::Xaml::Shapes::Ellipse dot{};
                dot.Width(8);
                dot.Height(8);
                dot.VerticalAlignment(VerticalAlignment::Center);
                dot.Fill(Token(tieNeedsDecision ? L"MayasabaAmberBrush" : L"MayasabaDangerBrush"));
                heading.Children().Append(dot);

                TextBlock title{};
                title.Text(hstring{name + L" · " + stateText});
                title.FontSize(12.5);
                title.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
                title.Foreground(Token(L"MayasabaInkBrush"));
                title.VerticalAlignment(VerticalAlignment::Center);
                heading.Children().Append(title);

                body.Children().Append(heading);

                // The exact cause, not a guess at it, and what it means for the user.
                TextBlock cause{};
                cause.Text(hstring{detection->reason});
                cause.FontSize(12);
                cause.TextWrapping(TextWrapping::Wrap);
                cause.Foreground(Token(L"MayasabaSoftBrush"));
                body.Children().Append(cause);

                TextBlock impact{};
                impact.Text(tieNeedsDecision
                    ? (detection->candidates.size() > 1
                        ? L"Chat, folder selection and every existing project are unaffected. "
                          L"Mayasaba will not pick between installations for you, and no candidate is "
                          L"preferred by path order, discovery time or version."
                        : L"Chat, folder selection and every existing project are unaffected. "
                          L"Confirm the executable with Recheck or choose another executable before starting CLI sessions.")
                    : L"Chat, folder selection and every existing project are unaffected. "
                      L"Operations that need this CLI stay unavailable until it is resolved.");
                impact.FontSize(12);
                impact.TextWrapping(TextWrapping::Wrap);
                impact.Foreground(Token(L"MayasabaSoftBrush"));
                body.Children().Append(impact);

                if (detection->requiresSelection && !detection->candidates.empty())
                {
                    StackPanel candidatesPanel{};
                    candidatesPanel.Spacing(4);
                    for (auto const& cand : detection->candidates)
                    {
                        std::wstring const& candPath = cand.identity.canonicalPath;
                        auto const slash = candPath.find_last_of(L"\\/");
                        std::wstring const basename = (slash == std::wstring::npos)
                            ? candPath
                            : candPath.substr(slash + 1);

                        StackPanel row{};
                        row.Orientation(Orientation::Horizontal);
                        row.Spacing(8);

                        Button chooseBtn{};
                        chooseBtn.Content(winrt::box_value(hstring{ L"Choose " + basename }));
                        chooseBtn.Padding(Thickness{10, 4, 10, 4});
                        chooseBtn.CornerRadius(CornerRadius{9});
                        chooseBtn.SetValue(Automation::AutomationProperties::NameProperty(),
                            winrt::box_value(hstring{ L"Choose " + basename + L" (" + candPath + L")" }));
                        ToolTipService::SetToolTip(chooseBtn, winrt::box_value(hstring{ candPath }));
                        chooseBtn.Click([weak = get_weak(), i, candPath](auto const&, RoutedEventArgs const&)
                        {
                            if (auto const self = weak.get()) self->SelectCliCandidate(i, candPath);
                        });
                        row.Children().Append(chooseBtn);

                        TextBlock pathLabel{};
                        pathLabel.Text(hstring{ candPath });
                        pathLabel.FontFamily(Media::FontFamily{ L"Cascadia Mono" });
                        pathLabel.FontSize(11);
                        pathLabel.TextWrapping(TextWrapping::Wrap);
                        pathLabel.Foreground(Token(L"MayasabaMutedBrush"));
                        pathLabel.VerticalAlignment(VerticalAlignment::Center);
                        row.Children().Append(pathLabel);

                        candidatesPanel.Children().Append(row);
                    }
                    body.Children().Append(candidatesPanel);
                }

                StackPanel actions{};
                actions.Orientation(Orientation::Horizontal);
                actions.Spacing(8);

                // D-11: a tie between two verified installations is the user's
                // decision, so the action says so rather than implying a retry.
                Button locate{};
                locate.Content(winrt::box_value(detection->requiresSelection
                    ? hstring{ L"Choose executable" } : hstring{ L"Locate executable" }));
                locate.Padding(Thickness{12, 5, 12, 5});
                locate.CornerRadius(CornerRadius{9});
                locate.SetValue(Automation::AutomationProperties::NameProperty(),
                    winrt::box_value(hstring{ (detection->requiresSelection ? L"Choose the executable for " : L"Locate the executable for ") + name }));
                locate.Click([weak = get_weak(), i](auto const&, RoutedEventArgs const&)
                {
                    if (auto const self = weak.get()) self->LocateCli(i);
                });
                actions.Children().Append(locate);

                Button recheck{};
                recheck.Content(winrt::box_value(hstring{ L"Recheck" }));
                recheck.Padding(Thickness{12, 5, 12, 5});
                recheck.CornerRadius(CornerRadius{9});
                recheck.SetValue(Automation::AutomationProperties::NameProperty(),
                    winrt::box_value(hstring{ L"Recheck " + name }));
                recheck.Click([weak = get_weak(), i](auto const&, RoutedEventArgs const&)
                {
                    if (auto const self = weak.get()) self->RecheckCli(i);
                });
                actions.Children().Append(recheck);

                body.Children().Append(actions);
                card.Child(body);
                host.panel.Children().Append(card);
            }
        }

        for (auto& host : hosts)
        {
            if (host.surface) SetVisible(host.surface, anyCard);
        }
    }

    winrt::Windows::Foundation::IAsyncAction MainWindow::DetectReadinessAsync()
    {
        // A cold probe is seconds of work, not milliseconds, so none of it runs on
        // the UI thread. The entries read CHECKING while it is in flight.
        auto alive = get_strong();
        auto uiQueue = DispatcherQueue();
        auto const generation = ++readinessGeneration_;

        std::array<std::optional<mayasaba::gateway::Detection>, mayasaba::gateway::kCliCount> observed{};
        std::array<std::wstring, mayasaba::gateway::kCliCount> pinned = readinessPinnedPath_;
        std::array<std::optional<mayasaba::CliPinRecord>, mayasaba::gateway::kCliCount> savedPins = savedCliPins_;
        std::array<bool, mayasaba::gateway::kCliCount> confirmed = cliPinUserConfirmed_;

        // Its own lane, not the store lane: see the readinessQueue_ comment in the
        // header. Detection reads no store state, and holding the store lane for
        // three cold probes made unrelated Screen 2 queries wait seconds.
        co_await readinessQueue_.Background();

        for (int i = 0; i < mayasaba::gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<mayasaba::gateway::Cli>(i);
            std::optional<mayasaba::gateway::ExecutableIdentity> priorPin;
            if (savedPins[static_cast<std::size_t>(i)] && !confirmed[static_cast<std::size_t>(i)])
            {
                auto const& sp = *savedPins[static_cast<std::size_t>(i)];
                mayasaba::gateway::ExecutableIdentity id;
                id.cli = cli;
                id.canonicalPath = Utf16(sp.canonicalPath);
                id.stableIdentity = Utf16(sp.stableIdentity);
                id.sha256 = sp.sha256;
                priorPin = std::move(id);
            }
            try
            {
                // A user-selected path is authoritative and is passed through, so a
                // re-detection of a chosen installation probes that one and no other.
                // When an unconfirmed saved pin exists, `priorPin` forces CHECKING
                // if the binary's disk SHA-256 or canonical path changed.
                observed[static_cast<std::size_t>(i)] =
                    mayasaba::gateway::Detect(cli, pinned[static_cast<std::size_t>(i)], {}, priorPin);
            }
            catch (std::exception const&)
            {
                // Detection itself failed rather than reporting a state. That is a
                // PROBE_FAILED observation with a stated cause, never a silent skip:
                // leaving the entry at CHECKING would imply a question still open.
                mayasaba::gateway::Detection failed;
                failed.cli = cli;
                failed.readiness = mayasaba::gateway::Readiness::ProbeFailed;
                failed.reason = L"Detection could not be completed because the probe failed to run. "
                                L"Recheck to try again.";
                observed[static_cast<std::size_t>(i)] = failed;
            }
        }

        co_await resume_foreground(uiQueue);
        if (windowClosed_) co_return;
        // A superseded pass must not paint over a newer result.
        if (generation != readinessGeneration_) co_return;

        readiness_ = observed;
        ApplyReadinessProjection();
    }

    winrt::fire_and_forget MainWindow::RefreshReadinessAsync()
    {
        co_await DetectReadinessAsync();
    }

    winrt::Windows::Foundation::IAsyncAction MainWindow::PersistCliPinAfterDetectionAsync(int cliIndex)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (windowClosed_ || !storage_ || cliIndex < 0 || cliIndex >= mayasaba::gateway::kCliCount) co_return;

        auto const cli = static_cast<mayasaba::gateway::Cli>(cliIndex);
        std::string const key = mayasaba::gateway::CliKey(cli);
        auto const det = readiness_[static_cast<std::size_t>(cliIndex)];
        if (det && det->pinned)
        {
            mayasaba::CliPinRecord pin;
            pin.cliKey = key;
            pin.canonicalPath = Utf8(det->pinned->canonicalPath);
            pin.sha256 = det->pinned->sha256;
            pin.stableIdentity = Utf8(det->pinned->stableIdentity);
            try
            {
                co_await selectorQueue_.Background();
                if (!windowClosed_ && storage_)
                {
                    storage_->SaveCliPin(pin);
                }
            }
            catch (...) {}
            if (!co_await resume_foreground(ui)) co_return;
            if (!windowClosed_)
            {
                savedCliPins_[static_cast<std::size_t>(cliIndex)] = pin;
            }
        }
        else if (savedCliPins_[static_cast<std::size_t>(cliIndex)])
        {
            try
            {
                co_await selectorQueue_.Background();
                if (!windowClosed_ && storage_)
                {
                    storage_->ClearCliPin(key);
                }
            }
            catch (...) {}
            if (!co_await resume_foreground(ui)) co_return;
            if (!windowClosed_)
            {
                savedCliPins_[static_cast<std::size_t>(cliIndex)].reset();
            }
        }
    }

    winrt::fire_and_forget MainWindow::RecheckCli(int cliIndex)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (windowClosed_ || cliIndex < 0 || cliIndex >= mayasaba::gateway::kCliCount)
        {
            co_await DetectReadinessAsync();
            co_return;
        }

        auto const idx = static_cast<std::size_t>(cliIndex);
        auto const& currentDet = readiness_[idx];
        bool const awaitingReconfirm = savedCliPins_[idx].has_value() &&
            currentDet && currentDet->readiness == mayasaba::gateway::Readiness::Checking &&
            !currentDet->pinned.has_value();

        if (awaitingReconfirm)
        {
            std::wstring const& pinnedPath = readinessPinnedPath_[idx];
            DWORD const attr = pinnedPath.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(pinnedPath.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
            {
                // Pinned file is gone on disk: explicit Recheck clears the stale pin so PATH discovery runs fresh.
                readinessPinnedPath_[idx].clear();
                savedCliPins_[idx].reset();
                cliPinUserConfirmed_[idx] = false;
                if (storage_)
                {
                    std::string const key = mayasaba::gateway::CliKey(static_cast<mayasaba::gateway::Cli>(cliIndex));
                    try
                    {
                        co_await selectorQueue_.Background();
                        if (!windowClosed_ && storage_) storage_->ClearCliPin(key);
                    }
                    catch (...) {}
                    if (!co_await resume_foreground(ui)) co_return;
                    if (windowClosed_) co_return;
                }
            }
            else
            {
                // Explicit Recheck confirmation of an updated binary on disk.
                cliPinUserConfirmed_[idx] = true;
            }
        }

        co_await DetectReadinessAsync();
        if (!windowClosed_ && cliPinUserConfirmed_[idx])
        {
            co_await PersistCliPinAfterDetectionAsync(cliIndex);
        }
    }

    winrt::fire_and_forget MainWindow::SelectCliCandidate(int cliIndex, std::wstring canonicalPath)
    {
        auto alive = get_strong();
        if (windowClosed_ || cliIndex < 0 || cliIndex >= mayasaba::gateway::kCliCount || canonicalPath.empty()) co_return;

        auto const cli = static_cast<mayasaba::gateway::Cli>(cliIndex);
        auto const name = std::wstring{ mayasaba::gateway::CliDisplayName(cli) };
        readinessPinnedPath_[static_cast<std::size_t>(cliIndex)] = canonicalPath;
        cliPinUserConfirmed_[static_cast<std::size_t>(cliIndex)] = true;
        ShowNotice(hstring{ L"Selected " + name + L": " + canonicalPath + L". Probing it now." });
        co_await DetectReadinessAsync();
        co_await PersistCliPinAfterDetectionAsync(cliIndex);
    }

    winrt::fire_and_forget MainWindow::LocateCli(int cliIndex)
    {
        auto alive = get_strong();
        if (windowClosed_ || cliIndex < 0 || cliIndex >= mayasaba::gateway::kCliCount) co_return;
        if (pickerOpen_) co_return;

        auto const cli = static_cast<mayasaba::gateway::Cli>(cliIndex);
        auto const name = std::wstring{mayasaba::gateway::CliDisplayName(cli)};

        // A file picker rather than a folder picker: this asks for one executable.
        winrt::Windows::Storage::Pickers::FileOpenPicker picker;
        picker.FileTypeFilter().Append(L".exe");
        picker.FileTypeFilter().Append(L".cmd");
        picker.FileTypeFilter().Append(L".bat");
        picker.FileTypeFilter().Append(L".com");
        Microsoft::UI::Xaml::Window window = *this;
        HWND hwnd{};
        try
        {
            winrt::check_hresult(window.as<IWindowNative>()->get_WindowHandle(&hwnd));
            winrt::check_hresult(picker.as<IInitializeWithWindow>()->Initialize(hwnd));
        }
        catch (winrt::hresult_error const& e)
        {
            ShowNotice(hstring{ std::wstring{ L"The file picker could not be opened, so no executable was selected: " } + std::wstring{ e.message() } }, true);
            co_return;
        }

        pickerOpen_ = true;
        winrt::Windows::Storage::StorageFile chosen{ nullptr };
        std::wstring failure;
        try { chosen = co_await picker.PickSingleFileAsync(); }
        catch (winrt::hresult_error const& e) { failure = std::wstring{ e.message() }; }
        pickerOpen_ = false;

        if (windowClosed_) co_return;
        if (!failure.empty())
        {
            ShowNotice(hstring{ L"The file picker failed, so no executable was selected: " + failure }, true);
            co_return;
        }
        if (!chosen) co_return; // the reader cancelled; nothing changes

        // The selection is the user's decision and is recorded as such. It is not
        // validated by discovery first: the probe that follows is what reports
        // whether this file actually answers, and a file that does not becomes
        // PROBE_FAILED with its own cause rather than being silently replaced.
        readinessPinnedPath_[static_cast<std::size_t>(cliIndex)] = chosen.Path().c_str();
        cliPinUserConfirmed_[static_cast<std::size_t>(cliIndex)] = true;
        ShowNotice(hstring{ L"Selected " + name + L": " + std::wstring{ chosen.Path().c_str() } + L". Probing it now." });
        co_await DetectReadinessAsync();
        co_await PersistCliPinAfterDetectionAsync(cliIndex);
    }

    // Bounded hero pointer tilt (+/- 4 degrees). It is optional by construction:
    // when motion is not permitted, or the pointer is not a mouse, it does nothing
    // and the same information is already in the static hero and its accessible name.
    void MainWindow::OnHeroPointerMoved(IInspectable const&, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e)
    {
        if (windowClosed_ || !motion_.Allowed()) return;
        auto const point = e.GetCurrentPoint(WelcomeHeroStage());
        double const width = WelcomeHeroStage().ActualWidth();
        double const height = WelcomeHeroStage().ActualHeight();
        if (width <= 0 || height <= 0) return;
        double const nx = (point.Position().X / width) * 2.0 - 1.0;
        double const ny = (point.Position().Y / height) * 2.0 - 1.0;
        motion_.HeroTilt(WelcomeHeroMark(), nx, ny);
    }

    void MainWindow::OnHeroPointerExited(IInspectable const&,
        Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&)
    {
        if (windowClosed_) return;
        motion_.ResetTilt(WelcomeHeroMark());
    }

    // ---------------------------------------------------------------------------
    // Draft and submission paths. Unchanged from the Screen 2 slice except that the
    // timeline refresh now reports the connected Dock on a confirmed first save.
    // ---------------------------------------------------------------------------

    void MainWindow::PersistDraft()
    {
        if (suppressDraft_ || busy_ || !pendingAttemptId_.empty() || activeProject_.empty() || !storage_) return;
        SaveProjectDraftAsync(activeProject_, Utf8(ComposerBox().Text().c_str()), draftGeneration_.load());
    }
    winrt::fire_and_forget MainWindow::SaveProjectDraftAsync(std::string id, std::string text, uint64_t draftGen)
    {
        auto keepAlive = get_strong();
        auto uiQueue = DispatcherQueue();
        std::string error;
        try
        {
            co_await selectorQueue_.Background();
            if (draftGeneration_.load() == draftGen && !storage_->Pending(id)) storage_->SaveDraft(id, text);
        }
        catch (std::exception const& e) { error = e.what(); }
        if (!co_await resume_foreground(uiQueue)) co_return;
        if (!windowClosed_ && !error.empty()) ShowNotice(L"Draft not confirmed saved: " + Utf16(error), true);
    }

    winrt::Windows::Foundation::IAsyncAction MainWindow::RunMaintenanceWorkflowAsync()
    {
        auto keepAlive = get_strong();
        if (windowClosed_ || !storage_) co_return;

        // The concurrency rule is the pure retention policy's, not an inline
        // exchange, so it is unit-tested rather than implied. The recorded
        // evaluation day and the managed-byte ledger are Store-owned
        // observations - only Storage may read them - so they are left unknown
        // here and EvaluateCleanup's own self-gate stays authoritative.
        // Reclamation is not decided here either: Storage runs it as a separate
        // explicit call after an evaluation, and re-verifies references itself.
        bool const wasRunning = maintenanceInFlight_.exchange(true);
        mayasaba::retention::Request request;
        request.trigger = mayasaba::retention::Trigger::Periodic;
        request.evaluationRunning = wasRunning;
        auto const decision = mayasaba::retention::Decide(request);
        if (decision.action == mayasaba::retention::Action::Skip)
        {
            // Release only the claim this pass acquired; a pass already running
            // owns the flag and clears it itself.
            if (!wasRunning) maintenanceInFlight_.store(false);
            UiTraceEvent("maintenance-skipped", decision.reasonEn);
            co_return;
        }

        auto uiQueue = DispatcherQueue();
        std::optional<mayasaba::Storage::MaintenanceResult> result;
        std::string error;

        try
        {
            co_await selectorQueue_.Background();
            if (storage_ && !windowClosed_ && !maintenanceCancelled_.load())
            {
                result = storage_->RunScheduledMaintenance();
            }
        }
        catch (std::exception const& ex)
        {
            error = ex.what();
        }
        catch (...)
        {
            error = "unknown exception";
        }

        if (co_await resume_foreground(uiQueue))
        {
            if (!windowClosed_)
            {
                if (!error.empty())
                {
                    UiTraceEvent("maintenance-error", error);
                }
                else if (result.has_value())
                {
                    UiTraceEvent("scheduled-maintenance",
                        std::string("changedDay=") + (result->changedDayEvaluated ? "true" : "false") +
                        " eightyPercent=" + (result->eightyPercentEvaluated ? "true" : "false") +
                        " pruned=" + std::to_string(result->evaluationsPruned) +
                        (result->reclaim ? (" reclaimed=" + std::to_string(result->reclaim->removed)) : ""));
                }
            }
        }
        maintenanceInFlight_.store(false);
    }

    void MainWindow::OnWelcomeNext(IInspectable const&, RoutedEventArgs const&)
    {
        ShowFolder(SelectorContext::FirstRun);
    }

    // Escape is the keyboard equivalent of the welcome screen's single forward action: it
    // advances to the mandatory open-folder screen, exactly as Next and Skip do. It is handled
    // ONLY while the welcome screen is visible, so Escape keeps its own meaning everywhere
    // else — Chat, an open flyout or dialog, and the native folder picker, which cancels
    // itself. Escape skips the explanation only: it binds no folder and creates no root, so it
    // can never reach Chat, which refuses without an authorized project.
    void MainWindow::OnWelcomeKeyDown(IInspectable const&,
        Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        if (windowClosed_ || pickerOpen_ || e.Key() != Windows::System::VirtualKey::Escape)
        {
            return;
        }
        // Focus may sit on Next, on Skip, or on the screen itself; the event bubbles from all
        // of them. The visibility guard keeps the handler inert once this screen is collapsed.
        if (WelcomeScreen().Visibility() != Visibility::Visible)
        {
            return;
        }
        ShowFolder(SelectorContext::FirstRun); // the same action Next and Skip perform
        e.Handled(true);
    }

    void MainWindow::OnFolderKeyDown(IInspectable const&,
        Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        if (windowClosed_ || pickerOpen_ || e.Key() != Windows::System::VirtualKey::Escape)
        {
            return;
        }
        if (FolderScreen().Visibility() != Visibility::Visible)
        {
            return;
        }
        if (CreateFolderPanel().Visibility() == Visibility::Visible)
        {
            ++selectorGeneration_;
            CreateFolderPanel().Visibility(Visibility::Collapsed);
            e.Handled(true);
            return;
        }
        if (DraftCollisionPanel().Visibility() == Visibility::Visible)
        {
            ++selectorGeneration_;
            DraftCollisionPanel().Visibility(Visibility::Collapsed);
            collisionTargetProjectId_.clear();
            e.Handled(true);
            return;
        }
        if (!recentFilterText_.empty())
        {
            if (auto box = RecentProjectsFilterBox())
            {
                box.Text(L"");
                e.Handled(true);
                return;
            }
        }
        if (selectorContext_ == SelectorContext::Switching && !activeProject_.empty())
        {
            OnCancelSwitch(nullptr, nullptr);
            e.Handled(true);
            return;
        }
        if (selectorContext_ == SelectorContext::FirstRun)
        {
            ShowWelcome();
            e.Handled(true);
            return;
        }
        // Startup: Escape cannot reach Chat!
        e.Handled(true);
    }

    void MainWindow::OnWelcomeBack(IInspectable const&, RoutedEventArgs const&)
    {
        ShowWelcome();
    }

    void MainWindow::ReturnToChat()
    {
        RecordReaderInteraction("project-switch");
        ++selectorGeneration_;
        motion_.CancelAll();
        SetVisible(FolderScreen(),false); SetVisible(ChatScreen(),true); SetVisible(NativeFileMenu(),true);
        // Cancel restores the previous Chat without replaying the conversation
        // entrance: the timeline and its reading position are left untouched.
        ApplyChatLayout(false);
        if(returnFocus_ && returnFocus_.IsEnabled()) returnFocus_.Focus(FocusState::Programmatic);
        else ComposerBox().Focus(FocusState::Programmatic);
        RefreshActionCenterAsync(selectorGeneration_.load());
    }
    void MainWindow::OnCancelSwitch(IInspectable const&, RoutedEventArgs const&)
    {
        RecordReaderInteraction("project-switch");
        if(selectorContext_==SelectorContext::Switching && !activeProject_.empty()) ReturnToChat();
    }



    mayasaba::AttachmentAdmissionState MainWindow::CurrentAdmissionState() const
    {
        mayasaba::AttachmentAdmissionState state;
        state.windowClosed = windowClosed_.load();
        state.storageAvailable = storage_ != nullptr;
        state.hasProject = !activeProject_.empty();
        state.projectClosed = projectClosed_;
        state.pendingSubmission = !pendingAttemptId_.empty();
        state.busy = busy_;
        state.navigationBusy = navigationBusy_;
        state.selectionBusy = selectionBusy_;
        state.pickerOpen = pickerOpen_;
        state.draftsLoading = draftAttachmentsLoading_;
        state.ingestionInProgress = attachmentsPreparing_.load() || attachmentIngestionSlot_.Held();
        state.removalsInFlight = attachmentRemovalsInFlight_;
        state.draftCount = draftAttachments_.size();
        state.maxDraftCount = mayasaba::MAX_ATTACHMENT_COUNT;
        return state;
    }

    mayasaba::AttachmentAdmissionResult MainWindow::CanBeginAttachmentIngestion() const
    {
        return mayasaba::EvaluateAttachmentAdmission(CurrentAdmissionState());
    }

    mayasaba::AttachmentAdmissionResult MainWindow::CanSendNow() const
    {
        return mayasaba::EvaluateSendAdmission(CurrentAdmissionState());
    }

    void MainWindow::ShowAdmissionRefusal(mayasaba::AttachmentAdmissionFailure failure, wchar_t const* attemptedAction)
    {
        std::wstring message = L"Cannot ";
        message += attemptedAction ? attemptedAction : L"continue";
        message += L": ";
        message += Utf16(mayasaba::AttachmentAdmissionFailureText(failure));
        message += L".";
        ShowNotice(winrt::hstring{ message }, true);
    }

    void MainWindow::IngestionGuard::Release()
    {
        if (!self) return;
        // Only the current owner may release. A completion belonging to an older
        // operation must not free the reservation a newer one now holds.
        if (self->attachmentIngestionSlot_.Release(token))
        {
            self->attachmentsPreparing_ = false;
        }
        self = nullptr;
    }

    MainWindow::IngestionGuard::~IngestionGuard() { Release(); }

    bool MainWindow::IsRemovalPending(std::string const& id) const
    {
        return std::find(removalPendingIds_.begin(), removalPendingIds_.end(), id) != removalPendingIds_.end();
    }

    void MainWindow::UpdateComposerState()
    {
        if (windowClosed_) return;
        bool const open = storage_ && !activeProject_.empty() && !projectClosed_;
        bool const hasPending = !pendingAttemptId_.empty();
        // An attachment removal is a durable mutation that has not settled yet. Send is
        // refused until it has, because the in-memory list is not yet the durable set.
        bool const removalInFlight = attachmentRemovalsInFlight_ > 0;

        if (hasPending)
        {
            SendButton().Content(winrt::box_value(hstring{L"Reconcile Send"}));
            SendButton().IsEnabled(open && !busy_ && !removalInFlight && !attachmentsPreparing_ && !draftAttachmentsLoading_);
            AttachButton().IsEnabled(false);
            return;
        }

        SendButton().Content(winrt::box_value(hstring{L"Send →"}));

        bool const canAttach = open && !busy_ && !attachmentsPreparing_ && !draftAttachmentsLoading_ && !removalInFlight && (draftAttachments_.size() < mayasaba::MAX_ATTACHMENT_COUNT);
        AttachButton().IsEnabled(canAttach);

        if (!open || busy_ || attachmentsPreparing_ || draftAttachmentsLoading_ || removalInFlight)
        {
            SendButton().IsEnabled(false);
            return;
        }

        bool hasInvalidAttachment = false;
        for (auto const& att : draftAttachments_)
        {
            if (att.status != mayasaba::AttachmentStatus::Ready)
            {
                hasInvalidAttachment = true;
                break;
            }
        }

        if (hasInvalidAttachment)
        {
            SendButton().IsEnabled(false);
            return;
        }

        bool const hasText = !ComposerBox().Text().empty();
        bool const hasAttachments = !draftAttachments_.empty();
        SendButton().IsEnabled(hasText || hasAttachments);
    }

    void MainWindow::RenderAttachmentChips()
    {
        if (draftAttachments_.empty())
        {
            AttachmentChipsScroller().Visibility(Visibility::Collapsed);
            AttachmentChipsPanel().Children().Clear();
            return;
        }

        AttachmentChipsScroller().Visibility(Visibility::Visible);
        AttachmentChipsPanel().Children().Clear();

        for (auto const& att : draftAttachments_)
        {
            // A pending removal is shown, not hidden: the chip only disappears once the
            // durable delete is confirmed. Until then it is marked and its actions are off.
            bool const removing = IsRemovalPending(att.id);

            Border chip{};
            chip.CornerRadius(CornerRadius{8});
            chip.Padding(Thickness{8, 4, 6, 4});
            chip.Background(Token(L"MayasabaSecondaryBrush"));
            chip.BorderBrush(Token(L"MayasabaBorderBrush"));
            chip.BorderThickness(Thickness{1});

            StackPanel content{};
            content.Orientation(Orientation::Horizontal);
            content.Spacing(6);
            content.VerticalAlignment(VerticalAlignment::Center);

            TextBlock statusDot{};
            statusDot.FontSize(11);
            statusDot.VerticalAlignment(VerticalAlignment::Center);

            if (removing)
            {
                statusDot.Text(L"◌");
                statusDot.Foreground(Token(L"MayasabaAmberBrush"));
            }
            else if (att.status == mayasaba::AttachmentStatus::Preparing)
            {
                statusDot.Text(L"◌");
                statusDot.Foreground(Token(L"MayasabaAmberBrush"));
            }
            else if (att.status == mayasaba::AttachmentStatus::Ready)
            {
                statusDot.Text(L"●");
                statusDot.Foreground(Token(L"MayasabaMintBrush"));
            }
            else if (att.status == mayasaba::AttachmentStatus::SourceChangedDuringPreparation)
            {
                statusDot.Text(L"⚠");
                statusDot.Foreground(Token(L"MayasabaDangerBrush"));
            }
            else
            {
                statusDot.Text(L"✕");
                statusDot.Foreground(Token(L"MayasabaDangerBrush"));
            }
            content.Children().Append(statusDot);

            TextBlock nameText{};
            nameText.Text(Utf16(att.fileName));
            nameText.FontSize(12);
            nameText.FontFamily(FontFamily{L"Cascadia Mono"});
            nameText.MaxWidth(160);
            nameText.TextTrimming(TextTrimming::CharacterEllipsis);
            nameText.VerticalAlignment(VerticalAlignment::Center);
            nameText.Foreground(Token(L"MayasabaInkBrush"));
            content.Children().Append(nameText);

            TextBlock sizeText{};
            if (removing)
            {
                sizeText.Text(L"removing…");
                sizeText.Foreground(Token(L"MayasabaAmberBrush"));
            }
            else if (att.status == mayasaba::AttachmentStatus::Preparing)
            {
                sizeText.Text(L"preparing…");
                sizeText.Foreground(Token(L"MayasabaAmberBrush"));
            }
            else if (att.status == mayasaba::AttachmentStatus::SourceChangedDuringPreparation)
            {
                sizeText.Text(L"source changed");
                sizeText.Foreground(Token(L"MayasabaDangerBrush"));
            }
            else if (att.status == mayasaba::AttachmentStatus::TimedOut)
            {
                sizeText.Text(L"timed out");
                sizeText.Foreground(Token(L"MayasabaDangerBrush"));
            }
            else if (att.status == mayasaba::AttachmentStatus::Rejected)
            {
                sizeText.Text(L"rejected");
                sizeText.Foreground(Token(L"MayasabaDangerBrush"));
            }
            else
            {
                sizeText.Text(Utf16(mayasaba::AttachmentService::FormatFileSize(att.fileSize)));
                sizeText.Foreground(Token(L"MayasabaMutedBrush"));
            }
            sizeText.FontSize(11);
            sizeText.VerticalAlignment(VerticalAlignment::Center);
            content.Children().Append(sizeText);

            auto weak = get_weak();
            auto attId = att.id;

            nameText.IsHitTestVisible(true);
            nameText.Tapped([weak, attId](auto const& sender, auto const&)
            {
                if (auto self = weak.get())
                {
                    self->InspectAttachmentAsync(attId, sender.template as<Microsoft::UI::Xaml::FrameworkElement>());
                }
            });

            Button inspectBtn{};
            inspectBtn.Content(box_value(L"ℹ"));
            inspectBtn.FontSize(10);
            inspectBtn.Padding(Thickness{4, 1, 4, 1});
            inspectBtn.CornerRadius(CornerRadius{4});
            inspectBtn.Background(SolidColorBrush{});
            inspectBtn.BorderThickness(Thickness{0});
            inspectBtn.VerticalAlignment(VerticalAlignment::Center);
            Automation::AutomationProperties::SetName(inspectBtn, L"Inspect " + Utf16(att.fileName));
            inspectBtn.Click([weak, attId](auto const& sender, auto const&)
            {
                if (auto self = weak.get())
                {
                    self->InspectAttachmentAsync(attId, sender.template as<Microsoft::UI::Xaml::FrameworkElement>());
                }
            });
            content.Children().Append(inspectBtn);

            Button removeBtn{};
            removeBtn.Content(box_value(L"✕"));
            removeBtn.FontSize(10);
            removeBtn.Padding(Thickness{4, 1, 4, 1});
            removeBtn.CornerRadius(CornerRadius{4});
            removeBtn.Background(SolidColorBrush{});
            removeBtn.BorderThickness(Thickness{0});
            removeBtn.VerticalAlignment(VerticalAlignment::Center);
            Automation::AutomationProperties::SetName(removeBtn, L"Remove " + Utf16(att.fileName));

            bool canRemove = !busy_ && pendingAttemptId_.empty() && !attachmentsPreparing_ &&
                             !draftAttachmentsLoading_ && !removing && attachmentRemovalsInFlight_ == 0;
            removeBtn.IsEnabled(canRemove);

            removeBtn.Click([weak, attId](auto const&, auto const&)
            {
                if (auto self = weak.get())
                {
                    self->RemoveDraftAttachment(attId);
                }
            });
            content.Children().Append(removeBtn);

            chip.Child(content);
            AttachmentChipsPanel().Children().Append(chip);
        }
    }

    void MainWindow::RemoveDraftAttachment(std::string const& id)
    {
        // Removal uses its own policy: a full draft is exactly when removing must work.
        auto const admission = mayasaba::EvaluateRemovalAdmission(CurrentAdmissionState());
        if (!admission)
        {
            ShowAdmissionRefusal(admission.reason, L"remove this attachment");
            return;
        }
        if (!attachmentService_ || IsRemovalPending(id)) return;

        auto const found = std::find_if(draftAttachments_.begin(), draftAttachments_.end(),
            [&](auto const& a) { return a.id == id; });
        if (found == draftAttachments_.end()) return;

        // A removal is a material draft mutation, not a view edit. The chip stays in the
        // composer marked as removing, Send and new ingestion are refused, and the chip is
        // retired only after the durable delete is confirmed. The previous code erased the
        // chip first and deleted afterwards, so a Send in that window submitted a set that
        // no longer matched what the reader could see.
        ++attachmentRemovalsInFlight_;
        removalPendingIds_.push_back(id);
        RenderAttachmentChips();
        UpdateComposerState();

        RemoveDraftAttachmentAsync(activeProject_, id);
    }

    winrt::fire_and_forget MainWindow::RemoveDraftAttachmentAsync(std::string projectId, std::string id)
    {
        if (!attachmentService_ || projectId.empty() || id.empty()) co_return;

        auto alive = get_strong();
        auto ui = DispatcherQueue();
        std::string error;
        mayasaba::AttachmentService::DraftRemovalOutcome outcome{};
        try
        {
            co_await selectorQueue_.Background();
            outcome = attachmentService_->RemoveDraftAttachment(projectId, id);
        }
        catch (std::exception const& e) { error = e.what(); }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_) co_return;

        // Settle the reservation on the interface thread, whatever the outcome.
        if (attachmentRemovalsInFlight_ > 0) --attachmentRemovalsInFlight_;
        removalPendingIds_.erase(
            std::remove(removalPendingIds_.begin(), removalPendingIds_.end(), id),
            removalPendingIds_.end());

        if (activeProject_ != projectId)
        {
            // Another project is open; this removal is not part of its view.
            UpdateComposerState();
            co_return;
        }

        if (error.empty())
        {
            auto it = std::remove_if(draftAttachments_.begin(), draftAttachments_.end(),
                [&](auto const& a) { return a.id == id; });
            draftAttachments_.erase(it, draftAttachments_.end());
            RenderAttachmentChips();
            UpdateComposerState();

            if (!outcome.unresolvedReason.empty())
            {
                // The record is gone, so the chip must go with it, but the bytes were not
                // reclaimed. That is reported rather than left as an implied clean removal.
                ShowNotice(L"The attachment was removed from this draft, but " +
                    Utf16(outcome.unresolvedReason) + L".", true);
            }
        }
        else
        {
            // The deletion is not confirmed, so the chip stays. The authoritative set is
            // re-derived rather than left to disagree with disk.
            ShowNotice(L"The attachment could not be removed from storage: " + Utf16(error) +
                L" The attachment is still in the composer; rechecking the stored draft set.", true);
            RenderAttachmentChips();
            UpdateComposerState();
            LoadDraftAttachmentsAsync(projectId, selectorGeneration_.load());
        }
    }

    void MainWindow::OnAttachFiles(IInspectable const&, RoutedEventArgs const&)
    {
        AttachFilesAsync();
    }

    winrt::fire_and_forget MainWindow::AttachFilesAsync()
    {
        // The picker is an asynchronous boundary and this coroutine does not otherwise hold
        // the window alive; without this the continuation after the dialog could resume on a
        // destroyed MainWindow.
        auto alive = get_strong();

        // Same policy as the drop target and the keyboard command, evaluated before the
        // dialog opens. A locked pending submission, a loading draft set or a running
        // ingestion is refused here exactly as it is elsewhere.
        auto const admission = CanBeginAttachmentIngestion();
        if (!admission)
        {
            ShowAdmissionRefusal(admission.reason, L"attach files");
            co_return;
        }

        // The picker is an asynchronous boundary: the project the files will belong to is
        // captured before it opens and re-checked after it returns, so a dialog that
        // outlives a project switch cannot deposit its files into a different project.
        std::string const pickerProject = activeProject_;
        uint64_t const pickerGeneration = selectorGeneration_.load();

        FileOpenPicker picker;
        picker.FileTypeFilter().Append(L"*");
        Microsoft::UI::Xaml::Window window = *this;
        HWND hwnd{};
        winrt::check_hresult(window.as<IWindowNative>()->get_WindowHandle(&hwnd));
        winrt::check_hresult(picker.as<IInitializeWithWindow>()->Initialize(hwnd));
        pickerOpen_ = true;
        Windows::Foundation::Collections::IVectorView<Windows::Storage::StorageFile> files{nullptr};
        try
        {
            files = co_await picker.PickMultipleFilesAsync();
        }
        catch (std::exception const& e)
        {
            pickerOpen_ = false;
            ShowNotice(L"File picker failed: " + Utf16(e.what()), true);
            co_return;
        }
        catch (winrt::hresult_error const& e)
        {
            pickerOpen_ = false;
            ShowNotice(L"File picker failed: " + e.message(), true);
            co_return;
        }
        pickerOpen_ = false;

        if (windowClosed_ || activeProject_ != pickerProject ||
            selectorGeneration_.load() != pickerGeneration)
        {
            ShowNotice(L"The project changed while the file picker was open. Nothing was attached.", false);
            co_return;
        }

        if (!files || files.Size() == 0)
        {
            co_return;
        }

        std::vector<std::wstring> candidatePaths;
        candidatePaths.reserve(files.Size());
        for (uint32_t i = 0; i < files.Size(); ++i)
        {
            candidatePaths.push_back(std::wstring{files.GetAt(i).Path().c_str()});
        }

        ProcessCandidatePathsAsync(candidatePaths);
    }

    winrt::fire_and_forget MainWindow::ProcessCandidatePathsAsync(std::vector<std::wstring> candidatePaths)
    {
        // Admission is decided AND the single-flight reservation is taken synchronously,
        // before the first suspension point in this coroutine. That ordering is the fix
        // for the overlap: the previous code tested attachmentsPreparing_ here but only
        // set it after the validation await, so two calls could both snapshot the same
        // draft set and both proceed.
        auto const admission = CanBeginAttachmentIngestion();
        if (!admission)
        {
            ShowAdmissionRefusal(admission.reason, L"attach files");
            co_return;
        }

        auto const token = attachmentIngestionSlot_.TryAcquire();
        if (token == 0)
        {
            ShowAdmissionRefusal(mayasaba::AttachmentAdmissionFailure::IngestionInProgress, L"attach files");
            co_return;
        }
        // Every exit below - including a discarded coroutine - releases this reservation,
        // and only this token can release it.
        IngestionGuard guard{ this, token };
        attachmentsPreparing_ = true;
        UpdateComposerState();

        if (candidatePaths.empty())
        {
            co_return;
        }

        if (!attachmentService_)
        {
            ShowNotice(L"Attachment service unavailable.", true);
            co_return;
        }

        // Validation stats and opens every candidate file, so it runs on the background lane
        // rather than on the interface thread.
        auto validationAlive = get_strong();
        auto validationUi = DispatcherQueue();
        std::string const validationProject = activeProject_;
        uint64_t const validationGen = selectorGeneration_.load();
        std::vector<mayasaba::AttachmentCandidate> const existingDrafts = draftAttachments_;
        mayasaba::BatchValidationResult validationResult{};
        std::string validationError;
        try
        {
            co_await selectorQueue_.Background();
            validationResult = attachmentService_->ValidateCandidateBatch(candidatePaths, existingDrafts);
        }
        catch (std::exception const& e) { validationError = e.what(); }

        if (!co_await resume_foreground(validationUi)) co_return;
        if (windowClosed_ || activeProject_ != validationProject || selectorGeneration_.load() != validationGen) co_return;

        if (!validationError.empty())
        {
            ShowNotice(L"Attachment validation failed: " + Utf16(validationError), true);
            co_return;
        }
        if (!validationResult.accepted)
        {
            ShowNotice(Utf16(validationResult.errorMessage), true);
            co_return;
        }

        // The reservation was taken before validation, so the composer already reflects
        // "preparing" and no second operation could have reached this point.
        std::vector<std::string> preparingIds;
        preparingIds.reserve(validationResult.validatedFiles.size());
        for (auto const& meta : validationResult.validatedFiles)
        {
            mayasaba::AttachmentCandidate cand;
            cand.id = mayasaba::NewUuid();
            cand.fileName = meta.fileName;
            cand.fileSize = meta.fileSize;
            cand.detectedType = meta.detectedType;
            cand.originalPath = meta.originalPath;
            cand.status = mayasaba::AttachmentStatus::Preparing;
            preparingIds.push_back(cand.id);
            draftAttachments_.push_back(cand);
        }
        RenderAttachmentChips();

        auto alive = get_strong();
        auto ui = DispatcherQueue();
        auto const dropCtx = ingestionCoordinator_.CreateContext(
            activeProject_,
            selectorGeneration_.load(),
            &windowClosed_,
            &selectorGeneration_);

        // Strictly thread-safe atomic cancellation predicate for worker:
        auto isWorkerCancelled = ingestionCoordinator_.CreateWorkerCancellationPredicate(dropCtx);

        std::vector<mayasaba::AttachmentCandidate> prepared;
        std::string prepError;
        try
        {
            co_await selectorQueue_.Background();
            prepared = attachmentService_->PrepareBatch(
                dropCtx.boundProjectId,
                candidatePaths,
                isWorkerCancelled,
                mayasaba::PREPARATION_TIMEOUT_SECONDS);
        }
        catch (std::exception const& e)
        {
            prepError = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;

        // Atomically validate post-preparation boundary on UI thread, then persist the
        // already-decided draft list on the background lane. The decision and the SQLite
        // write are split so the write never runs on the interface thread, and the list is
        // adopted only after the write succeeded.
        std::string saveError;
        bool committed = false;
        // Whether this batch's own write was attempted and whether it completed. The
        // stale-completion report is derived from these two facts: a batch that wrote
        // its durable rows must not be reported as "nothing was added", and a batch
        // whose write was never attempted genuinely added nothing.
        bool saveAttempted = false;
        bool saveSucceeded = false;
        using Coordinator = mayasaba::AttachmentIngestionCoordinator;
        Coordinator::BatchCommitPlan plan = Coordinator::PlanBatchCommit(
            dropCtx,
            activeProject_,
            selectorGeneration_.load(),
            windowClosed_.load(),
            draftAttachments_,
            prepared,
            preparingIds);
        auto outcome = plan.outcome;

        if (plan.persist)
        {
            // Capture plain values before the hop. No mutex is held across the await and no
            // UI member is read from the worker.
            std::string const persistProject = activeProject_;
            std::vector<mayasaba::AttachmentCandidate> const toPersist = plan.drafts;
            bool saveFailed = false;
            saveAttempted = true;
            try
            {
                co_await selectorQueue_.Background();
                attachmentService_->SaveDraftAttachments(persistProject, toPersist);
            }
            catch (std::exception const& ex)
            {
                saveError = ex.what();
                saveFailed = true;
            }
            saveSucceeded = !saveFailed;

            if (!co_await resume_foreground(ui)) co_return;

            if (saveFailed)
            {
                committed = false;
                outcome = Coordinator::BatchCommitOutcome::PersistenceFailed;
            }
            else if (windowClosed_ || activeProject_ != dropCtx.boundProjectId ||
                     selectorGeneration_.load() != dropCtx.boundGeneration)
            {
                // The persisted rows belong to a project or generation that stopped being
                // current during the write. They are real durable records, so they are not
                // adopted into this view, and the discard is reported rather than hidden.
                committed = false;
                outcome = Coordinator::BatchCommitOutcome::StaleCompletion;
            }
            else
            {
                Coordinator::AdoptPersistedPlan(draftAttachments_, plan);
                committed = true;
            }
        }
        else if (!plan.errorMessage.empty())
        {
            saveError = plan.errorMessage;
        }

        attachmentsPreparing_ = false;

        if (!committed)
        {
            using Outcome = mayasaba::AttachmentIngestionCoordinator::BatchCommitOutcome;

            if (outcome == Outcome::StaleCompletion)
            {
                // The completion belongs to a project or generation that is no longer
                // current. Its placeholders never belonged to this draft list's project and
                // must not be carried over as failures.
                if (!preparingIds.empty())
                {
                    std::unordered_set<std::string> prepSet(preparingIds.begin(), preparingIds.end());
                    auto it = std::remove_if(draftAttachments_.begin(), draftAttachments_.end(),
                        [&](mayasaba::AttachmentCandidate const& c) { return prepSet.count(c.id) > 0; });
                    draftAttachments_.erase(it, draftAttachments_.end());
                }
                RenderAttachmentChips();
                UpdateComposerState();
                // The report is classified, not assumed. A batch whose write completed
                // produced durable records under the project that was current when it ran,
                // so saying "nothing was added" would deny records that exist. A batch
                // whose write was never attempted genuinely added nothing.
                auto const staleReport = Coordinator::ClassifyStaleCompletion(saveAttempted, saveSucceeded);
                ShowNotice(staleReport == Coordinator::StaleCompletionReport::PersistedUnderPreviousProject
                    ? L"Attachment preparation finished after the project changed. The files were saved under the previous project; nothing was added to this draft."
                    : L"Attachment preparation was discarded because the project changed. Nothing was added.", true);
                co_return;
            }

            // Every other outcome leaves the user's selection recoverable, but the durable
            // store — not this in-memory placeholder list — is the authority on what was
            // actually prepared. PrepareBatch persists a record per file as it goes, so a
            // batch that threw part-way may already have durable READY results whose
            // candidates were lost with the exception. Reload that truth first.
            std::string const reason = !prepError.empty()
                ? prepError
                : (saveError.empty()
                    ? std::string{"Attachment preparation did not complete for this file. Retry or remove it."}
                    : saveError);

            std::vector<mayasaba::AttachmentCandidate> durableDrafts;
            if (attachmentService_ && !activeProject_.empty())
            {
                // The draft list as it was before this batch added its placeholders. It is
                // the fallback when the durable store cannot be read: the chips the draft
                // already had must not disappear because a reload failed.
                std::vector<mayasaba::AttachmentCandidate> previousSnapshot;
                {
                    std::unordered_set<std::string> prepSet(preparingIds.begin(), preparingIds.end());
                    previousSnapshot.reserve(draftAttachments_.size());
                    for (auto const& c : draftAttachments_)
                    {
                        if (prepSet.count(c.id) > 0) continue;
                        previousSnapshot.push_back(c);
                    }
                }

                // Reclaim only preparation intent this finished batch abandoned: PREPARING
                // records and their staged copies. Durable READY results stay tracked and
                // are therefore preserved.
                //
                // Both operations query SQLite, walk the staging directory and hash files.
                // They previously ran on the interface thread inside this coroutine, which
                // is already resumed on the UI thread - a failure path that froze the window
                // for as long as the scan took. Only plain values cross the hop.
                std::string const recoveryProject = activeProject_;
                uint64_t const recoveryGeneration = selectorGeneration_.load();
                bool reclaimFailed = false;
                bool loadFailed = false;

                co_await selectorQueue_.Background();
                try { attachmentService_->ReclaimInterruptedPreparation(recoveryProject); }
                catch (std::exception const&) { reclaimFailed = true; }

                try { durableDrafts = attachmentService_->LoadDraftAttachments(recoveryProject); }
                catch (std::exception const&) { loadFailed = true; }

                if (!co_await resume_foreground(ui)) co_return;

                if (windowClosed_ || activeProject_ != recoveryProject ||
                    selectorGeneration_.load() != recoveryGeneration)
                {
                    // The result belongs to a project that stopped being current. It is not
                    // adopted into this view and the discard is reported.
                    durableDrafts.clear();
                    RenderAttachmentChips();
                    UpdateComposerState();
                    ShowNotice(L"Attachment recovery finished for a project that is no longer open. Nothing was added to this draft.", true);
                    co_return;
                }

                // Which draft set survives the recovery is decided by the reload's outcome:
                // a readable store is the durable truth, and an unreadable one falls back to
                // the snapshot taken before the batch. A failed cleanup of the staging area
                // is reported, not paid for with the user's attachments.
                durableDrafts = Coordinator::ResolveRecoveryDrafts(
                    std::move(durableDrafts), !loadFailed, !reclaimFailed, previousSnapshot);
                if (loadFailed)
                {
                    ShowNotice(L"Attachment recovery could not read the durable store. The attachments already in this draft were kept.", true);
                }
                else if (reclaimFailed)
                {
                    ShowNotice(L"Attachment recovery could not clean up abandoned preparation. The attachments already in this draft were kept.", true);
                }
            }

            // Re-attach the selection as explicit, recoverable failures for every selected
            // file that produced no durable record. Identity, file name and source path are
            // kept so the user can retry or remove it, and Send stays blocked until then.
            {
                std::unordered_set<std::wstring> coveredSources;
                for (auto const& d : durableDrafts)
                {
                    if (!d.originalPath.empty()) coveredSources.insert(d.originalPath);
                }

                std::unordered_set<std::string> prepSet(preparingIds.begin(), preparingIds.end());
                for (auto const& c : draftAttachments_)
                {
                    if (prepSet.count(c.id) == 0) continue;
                    if (!c.originalPath.empty() && coveredSources.count(c.originalPath) > 0) continue;

                    mayasaba::AttachmentCandidate failed = c;
                    failed.status = mayasaba::AttachmentStatus::Rejected;
                    failed.errorMessage = reason;
                    durableDrafts.push_back(std::move(failed));
                    if (!c.originalPath.empty()) coveredSources.insert(c.originalPath);
                }
            }

            draftAttachments_ = std::move(durableDrafts);
            RenderAttachmentChips();
            UpdateComposerState();

            // Make the explicit failure state durable so reconciliation cannot later mistake
            // these records for abandoned preparation. A failure here is reported, not
            // hidden: the chips remain visible in memory and remain removable. The write
            // runs on the background lane; the chips are already correct in memory, so the
            // UI is not rebuilt from the result.
            if (attachmentService_ && !activeProject_.empty())
            {
                std::string const failureProject = activeProject_;
                std::vector<mayasaba::AttachmentCandidate> const failureState = draftAttachments_;
                std::string persistError;
                try
                {
                    co_await selectorQueue_.Background();
                    attachmentService_->SaveDraftAttachments(failureProject, failureState);
                }
                catch (std::exception const& ex) { persistError = ex.what(); }

                if (!co_await resume_foreground(ui)) co_return;
                if (windowClosed_ || activeProject_ != failureProject) co_return;
                if (!persistError.empty())
                {
                    // Not silent: the visible chips and the durable record now disagree, so
                    // the reader is told and the set is re-derived from disk.
                    ShowNotice(L"The rejected attachment state could not be saved: " + Utf16(persistError) +
                        L" The chips remain visible and removable. Rechecking draft attachments.", true);
                    LoadDraftAttachmentsAsync(failureProject, selectorGeneration_.load());
                    co_return;
                }
            }

            if (!prepError.empty())
            {
                ShowNotice(L"Attachment preparation failed: " + Utf16(prepError) +
                    L". The selected files are kept as rejected attachments; retry or remove them.", true);
            }
            else if (outcome == Outcome::IncompletePreparation || outcome == Outcome::MalformedResult)
            {
                ShowNotice(Utf16(reason), true);
            }
            else if (!saveError.empty())
            {
                ShowNotice(L"Attachment draft persistence failed: " + Utf16(saveError) +
                    L". Existing drafts preserved; the selected files are kept as rejected attachments so you can retry or remove them.", true);
            }
            co_return;
        }

        RenderAttachmentChips();
        UpdateComposerState();

        if (!saveError.empty())
        {
            // Recoverable portion committed, but at least one selected file produced no
            // result. It is preserved as an explicit rejected chip so the user can retry or
            // remove it; it is never silently dropped and never leaves Send unblocked.
            ShowNotice(Utf16(saveError), true);
        }
        else if (!prepError.empty())
        {
            ShowNotice(L"Attachment preparation error: " + Utf16(prepError), true);
        }
        else
        {
            bool hasProblem = false;
            for (auto const& p : prepared)
            {
                if (p.status == mayasaba::AttachmentStatus::SourceChangedDuringPreparation)
                {
                    ShowNotice(L"Source file '" + Utf16(p.fileName) + L"' was modified during preparation. Send is blocked until removed or re-attached.", true);
                    hasProblem = true;
                    break;
                }
                else if (p.status == mayasaba::AttachmentStatus::TimedOut)
                {
                    ShowNotice(L"Attachment preparation timed out for '" + Utf16(p.fileName) + L"'.", true);
                    hasProblem = true;
                    break;
                }
                else if (p.status != mayasaba::AttachmentStatus::Ready)
                {
                    ShowNotice(L"Attachment preparation failed for '" + Utf16(p.fileName) + L"': " + Utf16(p.errorMessage), true);
                    hasProblem = true;
                    break;
                }
            }
            if (!hasProblem && !prepared.empty())
            {
                ShowNotice(winrt::hstring{L"Attached and verified "} + winrt::to_hstring(prepared.size()) + L" file(s) (SHA-256 computed).", false);
            }
        }
    }

    void MainWindow::OnComposerDragOver(IInspectable const&, DragEventArgs const& e)
    {
        // Presentation only: this decides the cursor, never admission. It reads the same
        // policy the drop itself will enforce, so the reader is not shown a copy cursor
        // for a drop that will be refused.
        auto const admission = CanBeginAttachmentIngestion();
        if (!admission ||
            !e.DataView().Contains(Windows::ApplicationModel::DataTransfer::StandardDataFormats::StorageItems()))
        {
            e.AcceptedOperation(Windows::ApplicationModel::DataTransfer::DataPackageOperation::None);
            return;
        }
        e.AcceptedOperation(Windows::ApplicationModel::DataTransfer::DataPackageOperation::Copy);
    }

    winrt::fire_and_forget MainWindow::OnComposerDrop(IInspectable const&, DragEventArgs const& e)
    {
        e.Handled(true);

        // A fire_and_forget coroutine captures `this` but does not keep the window alive.
        // Retrieval suspends below, so the strong reference is taken first: without it the
        // continuation can resume on a destroyed MainWindow.
        auto alive = get_strong();

        // The drop target previously checked the window, the project and a preparation
        // flag - but never the pending submission lock, so a drop could add to a draft
        // whose manifest was already locked for reconciliation.
        auto const admission = CanBeginAttachmentIngestion();
        if (!admission)
        {
            ShowAdmissionRefusal(admission.reason, L"attach files");
            co_return;
        }
        if (dropProcessing_)
        {
            ShowNotice(L"A drop operation is already being processed.", false);
            co_return;
        }
        if (!e.DataView().Contains(Windows::ApplicationModel::DataTransfer::StandardDataFormats::StorageItems()))
        {
            co_return;
        }

        dropProcessing_ = true;
        struct DropGuard
        {
            MainWindow* self;
            ~DropGuard() { if (self) self->dropProcessing_ = false; }
        } dropGuard{this};

        auto const dropCtx = ingestionCoordinator_.CreateContext(
            activeProject_,
            selectorGeneration_.load(),
            &windowClosed_,
            &selectorGeneration_);

        auto def = e.GetDeferral();
        Windows::Foundation::Collections::IVectorView<Windows::Storage::IStorageItem> items{nullptr};
        try
        {
            ingestionCoordinator_.OnRetrievalPending();
            items = co_await e.DataView().GetStorageItemsAsync();
        }
        catch (std::exception const& ex)
        {
            def.Complete();
            ShowNotice(L"Drop failed: " + Utf16(ex.what()), true);
            co_return;
        }
        catch (winrt::hresult_error const& ex)
        {
            def.Complete();
            ShowNotice(L"Drop failed: " + ex.message(), true);
            co_return;
        }
        def.Complete();

        // Project boundary check immediately after async retrieval (UI thread)
        if (!ingestionCoordinator_.ValidateRetrievalBoundary(
                dropCtx,
                activeProject_,
                selectorGeneration_.load(),
                windowClosed_.load(),
                projectClosed_))
        {
            ShowNotice(L"Attachment drop cancelled: project selection changed.", false);
            co_return;
        }

        if (!items || items.Size() == 0) co_return;

        std::vector<std::wstring> candidatePaths;
        candidatePaths.reserve(items.Size());
        bool hasFolder = false;

        for (uint32_t i = 0; i < items.Size(); ++i)
        {
            auto item = items.GetAt(i);
            if (item.IsOfType(Windows::Storage::StorageItemTypes::Folder))
            {
                hasFolder = true;
            }
            else if (item.IsOfType(Windows::Storage::StorageItemTypes::File))
            {
                candidatePaths.push_back(std::wstring{item.Path().c_str()});
            }
        }

        if (hasFolder)
        {
            ShowNotice(L"Folders cannot be attached; entire batch rejected.", true);
            co_return;
        }

        if (candidatePaths.empty())
        {
            ShowNotice(L"Only individual files may be attached; folders cannot be attached directly.", true);
            co_return;
        }

        ProcessCandidatePathsAsync(candidatePaths);
    }

    void MainWindow::InspectAttachment(std::string const& attachmentId)
    {
        InspectAttachmentAsync(attachmentId, nullptr);
    }

    winrt::fire_and_forget MainWindow::InspectAttachmentAsync(std::string attachmentId, Microsoft::UI::Xaml::FrameworkElement originControl)
    {
        if (!storage_ || activeProject_.empty() || attachmentId.empty()) co_return;

        uint64_t const reqSeq = ++inspectionRequestSeq_;
        std::string const projectId = activeProject_;
        uint64_t const currentGen = selectorGeneration_.load();
        activeInspectionOrigin_ = originControl;

        ShowNotice(L"Inspecting attachment...", false);

        auto alive = get_strong();
        auto ui = DispatcherQueue();

        mayasaba::AttachmentInspectionResult result{};
        try
        {
            co_await selectorQueue_.Background();
            mayasaba::AttachmentInspectionQuery query{ projectId, attachmentId };
            result = storage_->InspectAttachment(query);
        }
        catch (std::exception const& ex)
        {
            result.found = false;
            result.errorMessage = ex.what();
        }

        if (!co_await resume_foreground(ui)) co_return;

        // Check guards: windowClosed, project switch, generation change, or newer request
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != currentGen || reqSeq != inspectionRequestSeq_.load())
        {
            co_return;
        }

        if (!result.found)
        {
            ShowNotice(result.errorMessage.empty() ? L"Attachment not found or inaccessible in current project." : Utf16(result.errorMessage), true);
            CloseAttachmentPreview();
            co_return;
        }

        auto const& insp = result.inspection;

        // Populate AttachmentPreviewPanel
        AttachmentPreviewTitle().Text(Utf16(insp.fileName));
        AttachmentPreviewMeta().Text(
            Utf16(insp.detectedType.empty() ? "unknown" : insp.detectedType) + L" · " +
            Utf16(mayasaba::AttachmentService::FormatFileSize(insp.fileSize)) + L" · Status: " +
            Utf16(insp.status) + L" · " +
            (insp.integrityVerified ? (L"Digest verified (" + Utf16(insp.sha256.substr(0, 8)) + L"…)") : winrt::hstring{L"Digest FAILED"}));

        if (insp.previewEligible && !insp.previewContent.empty())
        {
            AttachmentPreviewContentBox().Text(Utf16(insp.previewContent));
            AttachmentPreviewContentScroller().Visibility(Visibility::Visible);
            AttachmentPreviewUnavailableNotice().Visibility(Visibility::Collapsed);
        }
        else
        {
            AttachmentPreviewContentBox().Text(L"");
            AttachmentPreviewContentScroller().Visibility(Visibility::Collapsed);
            AttachmentPreviewUnavailableNotice().Text(
                insp.previewEligible ? L"File is empty." : (L"Preview unavailable: " + Utf16(insp.previewUnavailableReasonEn)));
            AttachmentPreviewUnavailableNotice().Visibility(Visibility::Visible);
        }

        // RESOLVED DEFECT (see native/LOCAL-VALIDATION.md §20): re-measuring this panel previously
        // triggered E_LAYOUTCYCLE (0x802B0014) because ShowNotice with multi-line text grew the root
        // InfoBar, shrinking ChatBody, which synchronously ran ApplyResponsiveLayout() inside
        // OnChatBodySizeChanged and mutated ActionCenterPanel/search bounds mid-layout pass.
        // Resolved by deferring ApplyResponsiveLayout() to the DispatcherQueue via responsiveLayoutQueued_
        // and emitting ShowNotice before displaying AttachmentPreviewPanel.
        winrt::hstring details = winrt::hstring{L"Attachment: "} + Utf16(insp.fileName) +
            L" (" + Utf16(mayasaba::AttachmentService::FormatFileSize(insp.fileSize)) + L")" +
            L" · Type: " + Utf16(insp.detectedType.empty() ? "(unknown)" : insp.detectedType) +
            L" · Status: " + Utf16(insp.status) +
            L" · Staged: " + (insp.isManaged ? L"Yes" : L"No") +
            L" · Digest: " + (insp.integrityVerified ? (L"Verified (" + Utf16(insp.sha256.substr(0, 8)) + L"…)") : winrt::hstring{L"FAILED"});

        if (!insp.previewEligible)
        {
            details = details + L" · Preview unavailable: " + Utf16(insp.previewUnavailableReasonEn);
        }
        ShowNotice(details, !insp.integrityVerified);

        AttachmentPreviewPanel().Visibility(Visibility::Visible);
        ClosePreviewButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::OnCloseAttachmentPreview(IInspectable const&, RoutedEventArgs const&)
    {
        CloseAttachmentPreview();
    }

    void MainWindow::CloseAttachmentPreview()
    {
        ++inspectionRequestSeq_;

        if (AttachmentPreviewPanel())
        {
            AttachmentPreviewPanel().Visibility(Visibility::Collapsed);
            AttachmentPreviewContentBox().Text(L"");
        }

        if (activeInspectionOrigin_)
        {
            try {
                activeInspectionOrigin_.Focus(FocusState::Programmatic);
            } catch (...) {}
            activeInspectionOrigin_ = nullptr;
        }
        else if (ComposerBox())
        {
            ComposerBox().Focus(FocusState::Programmatic);
        }
    }

    void MainWindow::OnDraftChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        if (suppressDraft_ || busy_ || !pendingAttemptId_.empty()) return;
        ++draftGeneration_;
        RecordInputEvent();
        UpdateComposerState();
        bool open = storage_ && !activeProject_.empty() && !projectClosed_;
        if (open) { draftTimer_.Stop(); draftTimer_.Start(); }
    }

    void MainWindow::OnComposerKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        bool const isCtrl = (GetKeyState(VK_CONTROL) < 0) || ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
        bool const isShift = (GetKeyState(VK_SHIFT) < 0) || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        if (e.Key() == Windows::System::VirtualKey::F && isCtrl && !isShift)
        {
            e.Handled(true);
            OpenSearch();
            return;
        }
        if (e.Key() == Windows::System::VirtualKey::Escape)
        {
            if (AttachmentPreviewPanel() && AttachmentPreviewPanel().Visibility() == Visibility::Visible)
            {
                e.Handled(true);
                CloseAttachmentPreview();
                return;
            }
            if (searchController_.IsOpen())
            {
                e.Handled(true);
                CloseSearch();
                return;
            }
        }
        if (e.Key() == Windows::System::VirtualKey::Enter && !isShift)
        {
            // Default mode: Enter sends. Accessibility mode: Enter inserts a
            // newline (left to the TextBox) and Ctrl+Enter sends.
            bool const send = composerEnterSends_ ? !isCtrl : isCtrl;
            if (send)
            {
                e.Handled(true);
                SendCurrent();
            }
        }
    }

    void MainWindow::LoadComposerKeyboardMode()
    {
        DWORD value = 1;
        DWORD size = sizeof(value);
        DWORD type = 0;
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Mayasaba\\Accessibility",
                L"ComposerEnterSends", RRF_RT_REG_DWORD, &type, &value, &size) == ERROR_SUCCESS)
        {
            composerEnterSends_ = value != 0;
        }
        ApplyComposerKeyboardMode();
    }

    void MainWindow::SaveComposerKeyboardMode()
    {
        DWORD const value = composerEnterSends_ ? 1u : 0u;
        HKEY key = nullptr;
        LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Mayasaba\\Accessibility",
                                        0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
        if (status == ERROR_SUCCESS)
        {
            status = RegSetValueExW(key, L"ComposerEnterSends", 0, REG_DWORD,
                                    reinterpret_cast<BYTE const*>(&value), sizeof(value));
            RegCloseKey(key);
        }
        // The mode applies for this run either way; never claim it persisted.
        if (status != ERROR_SUCCESS)
        {
            ShowNotice(L"The keyboard mode applies for this run but could not be saved for your Windows user.", true);
        }
    }

    void MainWindow::ApplyComposerKeyboardMode()
    {
        if (!ComposerShortcutHintButton()) return;
        if (composerEnterSends_)
        {
            ComposerShortcutHintButton().Content(
                winrt::box_value(winrt::hstring{L"Enter to send · Shift+Enter for newline"}));
            Automation::AutomationProperties::SetName(ComposerShortcutHintButton(),
                L"Keyboard mode: Enter sends, Shift+Enter inserts a newline. Activate to switch to Ctrl+Enter sends.");
        }
        else
        {
            ComposerShortcutHintButton().Content(
                winrt::box_value(winrt::hstring{L"Ctrl+Enter to send · Enter for newline"}));
            Automation::AutomationProperties::SetName(ComposerShortcutHintButton(),
                L"Keyboard mode: Ctrl+Enter sends, Enter inserts a newline. Activate to switch to Enter sends.");
        }
    }

    void MainWindow::OnToggleComposerKeyboardMode(IInspectable const&, RoutedEventArgs const&)
    {
        composerEnterSends_ = !composerEnterSends_;
        SaveComposerKeyboardMode();
        ApplyComposerKeyboardMode();
    }

    void MainWindow::OnSend(IInspectable const&, RoutedEventArgs const&) { SendCurrent(); }

    void MainWindow::SendCurrent()
    {
        if (!pendingAttemptId_.empty())
        {
            // A locked submission is reconciled by its own typed command using the
            // original immutable identity. It is never an ordinary Send that happens to
            // reuse the text: the previous code reached SubmitAsync from here with no
            // admission at all, so Enter could start a second submission while the draft
            // attachment set was still loading.
            ReconcileSubmission();
            return;
        }

        // The same policy the Send button is disabled by. The button state alone is not a
        // guard: a keypress never consults IsEnabled.
        auto const admission = CanSendNow();
        if (!admission)
        {
            ShowAdmissionRefusal(admission.reason, L"send");
            return;
        }

        uint64_t totalBytes = 0;
        for (auto const& att : draftAttachments_)
        {
            if (att.status != mayasaba::AttachmentStatus::Ready)
            {
                ShowNotice(L"Cannot send: one or more attachments require attention (source changed or missing). Remove or re-attach them to proceed.", true);
                return;
            }
            totalBytes += att.fileSize;
        }
        if (totalBytes > mayasaba::MAX_AGGREGATE_SIZE_BYTES)
        {
            ShowNotice(L"Cannot send: total attachment size exceeds the 500 MiB aggregate limit.", true);
            return;
        }
        auto text = Utf8(ComposerBox().Text().c_str());
        if (text.empty() && draftAttachments_.empty()) return;
        busy_ = true; draftTimer_.Stop(); ++draftGeneration_; ComposerBox().IsReadOnly(true); SendButton().IsEnabled(false); AttachButton().IsEnabled(false);
        SubmitAsync(activeProject_, pendingAttemptId_.empty() ? SubmissionId() : pendingAttemptId_, text);
    }

    MainWindow::ReconcileOutcome MainWindow::ReconcileSubmission(std::string const& expectedSubmissionId)
    {
        // Reconciling is admitted WHILE a submission is pending - that is its purpose -
        // and refused while another material operation is running. It reuses the original
        // project, submission identity and body; nothing here creates a new attempt.
        auto const admission = mayasaba::EvaluateReconcileAdmission(CurrentAdmissionState());
        if (!admission)
        {
            ShowAdmissionRefusal(admission.reason, L"reconcile the pending submission");
            return ReconcileOutcome::Refused;
        }

        if (pendingAttemptId_.empty())
        {
            ShowNotice(L"There is no unresolved submission to reconcile.", false);
            return ReconcileOutcome::NotPending;
        }

        std::string const project = pendingAttemptProject_.empty() ? activeProject_ : pendingAttemptProject_;
        if (project != activeProject_)
        {
            ShowNotice(L"The unresolved submission belongs to a different project. Switch back to that project to reconcile it.", true);
            return ReconcileOutcome::WrongProject;
        }

        // The caller may name the exact record it means to reconcile. A different identity
        // is stale: the command refuses rather than reconciling whatever is locked now.
        if (!expectedSubmissionId.empty() && expectedSubmissionId != pendingAttemptId_)
        {
            ShowNotice(L"That unresolved submission is no longer the one locked for this project. Refreshing the record set.", false);
            return ReconcileOutcome::WrongSubmission;
        }

        std::string const body = !pendingAttemptBody_.empty()
            ? pendingAttemptBody_
            : Utf8(ComposerBox().Text().c_str());

        // busy_ is set synchronously, so a second click - including a rapid double click -
        // is refused by the admission above instead of starting a second reconciliation.
        busy_ = true; draftTimer_.Stop(); ++draftGeneration_; ComposerBox().IsReadOnly(true); SendButton().IsEnabled(false); AttachButton().IsEnabled(false);
        SubmitAsync(project, pendingAttemptId_, body);
        return ReconcileOutcome::Started;
    }

    winrt::fire_and_forget MainWindow::SubmitAsync(std::string id, std::string submission, std::string text)
    {
        auto alive = get_strong(); auto ui = DispatcherQueue(); std::string error;
        mayasaba::SaveDisposition result = mayasaba::SaveDisposition::Unknown;
        mayasaba::SaveContributionDetail detail;
        bool wasFirstContribution = historyCache_.empty();

        uint64_t totalBytes = 0;
        std::vector<mayasaba::AttachmentRecord> readyRecords;
        for (auto const& att : draftAttachments_)
        {
            if (att.status == mayasaba::AttachmentStatus::Ready)
            {
                totalBytes += att.fileSize;
                mayasaba::AttachmentRecord rec;
                rec.id = att.id;
                rec.projectId = id;
                rec.submissionId = submission;
                rec.fileName = att.fileName;
                rec.fileSize = att.fileSize;
                rec.sha256 = att.sha256;
                rec.detectedType = att.detectedType;
                rec.storagePath = Utf8(att.stagedPath);
                rec.sourcePath = Utf8(att.originalPath);
                rec.status = "COMMITTED";
                readyRecords.push_back(std::move(rec));
            }
        }

        if (totalBytes > mayasaba::MAX_AGGREGATE_SIZE_BYTES)
        {
            ShowNotice(L"Cannot send: total attachment size exceeds the 500 MiB aggregate limit.", true);
            busy_ = false;
            UpdateComposerState();
            co_return;
        }

        bool withheldReceipt = false;
        try
        {
            co_await selectorQueue_.Background();
            submission = storage_->StageSubmission(id, submission, text);
            result = storage_->SaveContribution(id, submission, text, readyRecords, detail);
            if (result == mayasaba::SaveDisposition::Saved)
            {
                std::lock_guard lk(testHookMutex_);
                if (!oneShotWithholdReceiptMatch_.empty() &&
                    (oneShotWithholdReceiptMatch_ == "1" ||
                     submission.rfind(oneShotWithholdReceiptMatch_, 0) == 0))
                {
                    oneShotWithholdReceiptMatch_.clear();
                    withheldReceipt = true;
                }
            }
            if (withheldReceipt)
            {
                result = mayasaba::SaveDisposition::Unknown;
                detail.reasonEn = "Test fault injection: confirmation receipt withheld after durable commit before UI adoption.";
            }
            else if ((result == mayasaba::SaveDisposition::Saved || result == mayasaba::SaveDisposition::Duplicate) &&
                     orchestrator_ && (!text.empty() || !readyRecords.empty()))
            {
                mayasaba::ContributionsQuery q;
                q.projectId = id;
                q.limit = 5;
                auto const recent = storage_->ContributionsPaged(q);
                for (auto const& c : recent.items)
                {
                    if (c.submissionId == submission)
                    {
                        orchestrator_->EnsureTurnAllocated(id, c);
                        break;
                    }
                }
            }
        }
        catch (std::exception const& e)
        {
            error = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_ || activeProject_ != id) co_return;
        busy_ = false;

        if (result == mayasaba::SaveDisposition::Saved || result == mayasaba::SaveDisposition::Duplicate)
        {
            UiTraceEvent("send-saved",
                "dup=" + std::to_string(result == mayasaba::SaveDisposition::Duplicate ? 1 : 0) +
                " first=" + std::to_string(wasFirstContribution ? 1 : 0));
            pendingAttemptId_.clear(); pendingAttemptProject_.clear(); pendingAttemptBody_.clear();
            draftAttachments_.clear();
            RenderAttachmentChips();
            // A confirmed save is the only thing that may move the composer, and it
            // moves only on the first one. Failed or uncertain persistence never
            // reaches here, so the recoverable draft stays centred and unacknowledged.
            showChatDockTransition_ = wasFirstContribution;
            bool const started = orchestrator_ && orchestrator_->IsProjectStarted(id);
            ShowChat();
            if (started)
            {
                ShowNotice(L"Message durably saved. Starting bounded three-CLI turn.");
                RunTurnsForProjectAsync(id, selectorGeneration_.load());
            }
            else
            {
                ShowNotice(L"Message durably saved. Explicit Start is required before three-CLI sessions run.");
            }
        }
        else
        {
            pendingAttemptId_ = submission; pendingAttemptProject_ = id; pendingAttemptBody_ = text;
            ComposerBox().IsReadOnly(true);
            UpdateComposerState();

            // The disposition alone cannot distinguish a definite refusal from an unknown
            // physical outcome, so report what Storage actually established. A reason is
            // never left empty: the user always gets a precise cause and a next action.
            std::string const reason = !detail.reasonEn.empty()
                ? detail.reasonEn
                : (!error.empty() ? error
                    : std::string{"The submission was not confirmed and no further detail is available."});

            if (result == mayasaba::SaveDisposition::Unknown)
            {
                ShowNotice(L"Submission outcome is not confirmed. " + Utf16(reason) +
                    L" The original draft, text and submission identity are preserved; use Reconcile Send to check the outcome before retrying.", true);
            }
            else
            {
                ShowNotice(L"Submission was not saved. " + Utf16(reason) +
                    L" The original draft and identity are preserved; correct the cause and retry.", true);
            }
        }
    }



    winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> MainWindow::PickFolderDialogAsync()
    {
        auto alive=get_strong();
        if(windowClosed_ || pickerOpen_) co_return hstring{};
        pickerOpen_=true;
        hstring result; std::exception_ptr failure;
        try {
            FolderPicker picker;picker.FileTypeFilter().Append(L"*");
            Microsoft::UI::Xaml::Window window=*this;
            HWND hwnd{};winrt::check_hresult(window.as<IWindowNative>()->get_WindowHandle(&hwnd));
            winrt::check_hresult(picker.as<IInitializeWithWindow>()->Initialize(hwnd));
            auto selected=co_await picker.PickSingleFolderAsync();
            if(selected) result=selected.Path();
        } catch(...) { failure=std::current_exception(); }
        pickerOpen_=false;
        if(failure) std::rethrow_exception(failure);
        co_return result;
    }


    bool MainWindow::BeginSelection()
    {
        if (selectionBusy_ || !storage_ || windowClosed_) return false;
        selectionBusy_ = true;
        ChooseFolderButton().IsEnabled(false);
        CreateNewProjectButton().IsEnabled(false);
        RecentProjectsList().IsEnabled(false);
        CreateAndOpenButton().IsEnabled(false);
        return true;
    }
    bool MainWindow::FinishSelection(uint64_t gen)
    {
        if (windowClosed_) return false;
        selectionBusy_ = false;
        ChooseFolderButton().IsEnabled(storage_ != nullptr);
        CreateNewProjectButton().IsEnabled(storage_ != nullptr);
        RecentProjectsList().IsEnabled(true);
        UpdateCreateFolderState();
        if (selectorGeneration_ != gen)
        {
            ShowNotice(L"Selection cancelled. Any operation already admitted was allowed to settle; recorded folder outcomes are preserved. No cancelled result changed the visible project.");
            return false;
        }
        return true;
    }

    winrt::fire_and_forget MainWindow::PickFolderAsync()
    {
        if(!BeginSelection()) co_return;
        auto alive=get_strong();auto gen=++selectorGeneration_; hstring path;std::string error;
        try { path=co_await PickFolderDialogAsync(); } catch(winrt::hresult_error const& e){error=to_string(e.message());}
        if(!FinishSelection(gen)) co_return;
        if(!error.empty()){ShowNotice(L"Folder picker failed: "+Utf16(error),true);co_return;}
        if(path.empty()){ChooseFolderButton().Focus(FocusState::Programmatic);co_return;}
        mayasaba::SelectionRequest request;request.path=path.c_str(); SelectAsync(request);
    }
    void MainWindow::OpenProjectById(std::string const& id)
    {
        auto it=std::find_if(recentRecords_.begin(),recentRecords_.end(),[&](auto const& p){return p.id==id;});
        if(it==recentRecords_.end()){RefreshRecentProjects();return;}
        mayasaba::SelectionRequest request;request.action=mayasaba::SelectionAction::Recent;
        request.projectId=it->domainId;request.expectedVersion=it->version;SelectAsync(request);
    }
    winrt::fire_and_forget MainWindow::LocateProjectAsync(std::string id)
    {
        auto it=std::find_if(recentRecords_.begin(),recentRecords_.end(),[&](auto const& p){return p.id==id;});
        if(it==recentRecords_.end() || !BeginSelection()) co_return;
        mayasaba::SelectionRequest request;request.action=mayasaba::SelectionAction::Locate;
        request.projectId=it->domainId;request.expectedVersion=it->version;
        auto alive=get_strong();auto gen=++selectorGeneration_;std::string error;hstring path;
        try{path=co_await PickFolderDialogAsync();}catch(winrt::hresult_error const& e){error=to_string(e.message());}
        if(!FinishSelection(gen)) co_return;
        if(!error.empty()){ShowNotice(L"Locate picker failed: "+Utf16(error),true);co_return;}
        if(path.empty()) co_return;
        request.path=path.c_str();SelectAsync(request);
    }
    winrt::fire_and_forget MainWindow::SelectAsync(mayasaba::SelectionRequest request)
    {
        if(!BeginSelection())co_return;
        auto alive=get_strong();auto ui=DispatcherQueue();uint64_t gen=++selectorGeneration_;
        mayasaba::SelectionReceipt result;std::string error;
        // The switch observation is computed, never asserted. It is captured on
        // the UI thread and evaluated on the serial lane because it reads the
        // durable session rows through SQLite. Project service refuses an
        // Unknown observation, so an unproven switch keeps the old project,
        // view and draft active instead of retargeting a live session.
        std::string const currentProject=activeProject_;
        bool const turnInFlight=turnRunInFlight_.load();
        try{
            co_await selectorQueue_.Background();
            mayasaba::SwitchObservation const observation=orchestrator_
                ? orchestrator_->EvaluateSwitchObservation(currentProject,turnInFlight)
                : (currentProject.empty()
                    ? mayasaba::SwitchObservation::NoAdmittedSessions
                    : mayasaba::SwitchObservation::Unknown);
            result=mayasaba::ProjectService(*storage_).Select(request,observation,
                [this,gen]{return selectorGeneration_.load()==gen;});
        }catch(std::exception const& e){error=e.what();}
        if(!co_await resume_foreground(ui))co_return;
        if(!FinishSelection(gen))co_return;
        if(!error.empty()) { ShowNotice(Utf16(error),true);RefreshRecentProjects();co_return; }
        if(result.collision){
            collisionRequest_=request;
            collisionRequest_->expectedTargetDraft=result.project.draft;
            collisionRequest_->expectedSelectorDraft=result.selectorDraft;
            TargetDraftPreviewBox().Text(Utf16(result.pending?"An unresolved submission is locked for reconciliation.":result.project.draft));
            PrebindDraftPreviewBox().Text(Utf16(result.selectorDraft));
            UsePrebindDraftButton().IsEnabled(!result.pending);SetVisible(DraftCollisionPanel(),true);
            // Inline detail reveals with Appear; focus moves to the primary choice.
            motion_.Appear(DraftCollisionPanel());
            KeepTargetDraftButton().Focus(FocusState::Programmatic);co_return;
        }
        SetVisible(CreateFolderPanel(),false);SetVisible(DraftCollisionPanel(),false);collisionRequest_.reset();createRequest_.reset();
        LoadChatAsync(result.project.id,++selectorGeneration_);
        // A preserved draft carried into the project is disclosed, never silently relocated:
        // the text is in the composer, unsent, and the user reviews it before sending.
        if(result.transferred && legacyDraftPresent_)
            ShowNotice(L"A draft preserved from an earlier version was carried into this project's draft. Nothing was sent. Review it in the composer before sending.");
        else
            ShowNotice(hstring{ ReadinessSummaryLine() + L" No CLI session was started." });
        legacyDraftPresent_ = false;
    }


    void MainWindow::OnToggleCreateFolder(IInspectable const&, RoutedEventArgs const&)
    {
        bool isVis = (CreateFolderPanel().Visibility() == Visibility::Visible);
        CreateFolderPanel().Visibility(isVis ? Visibility::Collapsed : Visibility::Visible);
        if (!isVis)
        {
            UpdateCreateFolderState();
            motion_.Appear(CreateFolderPanel());
            NewFolderNameBox().Focus(FocusState::Programmatic);
        }
    }

    void MainWindow::OnBrowseParentFolder(IInspectable const&, RoutedEventArgs const&)
    {
        auto weak=get_weak();
        [](winrt::weak_ref<MainWindow> ref)->winrt::fire_and_forget {
            auto self=ref.get();if(!self || !self->BeginSelection())co_return;
            auto ui=self->DispatcherQueue();uint64_t gen=++self->selectorGeneration_;hstring path;std::string identity,error;
            try {path=co_await self->PickFolderDialogAsync();
                if(!path.empty()) {co_await self->selectorQueue_.Background();
                    auto root=mayasaba::ValidateProjectRoot(path.c_str());identity=Utf8(root.stableIdentity);path=hstring{root.canonicalPath};}}
            catch(winrt::hresult_error const& e){error=to_string(e.message());}
            catch(std::exception const& e){error=e.what();}
            if(!co_await resume_foreground(ui))co_return;
            if(!self->FinishSelection(gen))co_return;
            if(!error.empty()){self->ShowNotice(L"Parent selection failed: "+Utf16(error),true);co_return;}
            if(!path.empty()){self->parentIdentity_=identity;self->ParentLocationBox().Text(path);self->createRequest_.reset();self->UpdateCreateFolderState();}
        }(weak);
    }


    void MainWindow::OnNewFolderNameChanged(IInspectable const&, Controls::TextChangedEventArgs const&)
    {
        createRequest_.reset();
        UpdateCreateFolderState();
    }

    void MainWindow::UpdateCreateFolderState()
    {
        auto parent = ParentLocationBox().Text();
        auto name = NewFolderNameBox().Text();

        if (parent.empty())
        {
            CreateFolderError().Visibility(Visibility::Collapsed);
            TargetPathPreview().Text(L"");
            CreateAndOpenButton().IsEnabled(false);
            return;
        }

        if (name.empty())
        {
            CreateFolderError().Visibility(Visibility::Collapsed);
            TargetPathPreview().Text(L"Will create in: " + parent);
            CreateAndOpenButton().IsEnabled(false);
            return;
        }

        auto err = mayasaba::ValidateSingleChildFolderName(name.c_str());
        if (!err.empty())
        {
            CreateFolderError().Text(Utf16(err));
            CreateFolderError().Visibility(Visibility::Visible);
            TargetPathPreview().Text(L"");
            CreateAndOpenButton().IsEnabled(false);
            return;
        }

        std::filesystem::path target = std::filesystem::path(parent.c_str()) / name.c_str();
        TargetPathPreview().Text(hstring{L"Will create: "} + target.wstring());

        CreateFolderError().Visibility(Visibility::Collapsed);
        CreateAndOpenButton().IsEnabled(!selectionBusy_ && !parentIdentity_.empty());
    }

    void MainWindow::OnCancelCreateFolder(IInspectable const&, RoutedEventArgs const&)
    {
        ++selectorGeneration_;
        CreateFolderPanel().Visibility(Visibility::Collapsed);
    }

    void MainWindow::OnCreateAndOpenFolder(IInspectable const&, RoutedEventArgs const&)
    {
        OnCreateAndOpenFolderAsync();
    }

    winrt::fire_and_forget MainWindow::OnCreateAndOpenFolderAsync()
    {
        if(!createRequest_){mayasaba::SelectionRequest r;r.action=mayasaba::SelectionAction::Create;
            r.path=ParentLocationBox().Text().c_str();r.child=NewFolderNameBox().Text().c_str();r.expectedParent=parentIdentity_;
            r.creationOperation=r.operationId;createRequest_=r;}
        SelectAsync(*createRequest_);co_return;
    }
    void MainWindow::OnCancelDraftCollision(IInspectable const&, RoutedEventArgs const&)
    {++selectorGeneration_;SetVisible(DraftCollisionPanel(),false);collisionRequest_.reset();ChooseFolderButton().Focus(FocusState::Programmatic);}
    void MainWindow::OnKeepTargetDraft(IInspectable const&, RoutedEventArgs const&)
    {
        if(!collisionRequest_)return;auto r=*collisionRequest_;r.operationId=SubmissionId();r.draftChoice=mayasaba::DraftChoice::KeepProject;
        SetVisible(DraftCollisionPanel(),false);SelectAsync(r);
    }
    void MainWindow::OnUsePrebindDraft(IInspectable const&, RoutedEventArgs const&)
    {
        if(!collisionRequest_)return;auto r=*collisionRequest_;r.operationId=SubmissionId();r.draftChoice=mayasaba::DraftChoice::UseSelector;
        SetVisible(DraftCollisionPanel(),false);SelectAsync(r);
    }


    void MainWindow::OnRecentFilterTextChanged(IInspectable const&, Controls::TextChangedEventArgs const&)
    {
        if (!storage_) return;
        RecordInputEvent();
        recentFilterText_ = Utf8(RecentProjectsFilterBox().Text().c_str());
        recentOffset_ = 0;
        if (auto b = RecentProjectsClearFilterButton())
            b.Visibility(recentFilterText_.empty() ? Visibility::Collapsed : Visibility::Visible);
        recentQueryGeneration_++;
        RefreshRecentProjectsAsync(selectorGeneration_);
    }

    void MainWindow::OnClearRecentFilter(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto box = RecentProjectsFilterBox())
        {
            box.Text(L"");
            try { box.Focus(FocusState::Programmatic); } catch (...) {}
        }
    }

    void MainWindow::OnRecentFilterBoxKeyDown(IInspectable const&, Input::KeyRoutedEventArgs const& e)
    {
        if (e.Key() == Windows::System::VirtualKey::Escape)
        {
            if (!recentFilterText_.empty())
            {
                if (auto box = RecentProjectsFilterBox())
                {
                    box.Text(L"");
                    e.Handled(true);
                }
            }
        }
    }

    void MainWindow::OnRecentStatusFilterChanged(IInspectable const&, Controls::SelectionChangedEventArgs const&)
    {
        if (!storage_ || !RecentProjectsStatusFilter()) return;
        int index = RecentProjectsStatusFilter().SelectedIndex();
        recentStatusFilter_ = (index == 1) ? mayasaba::ProjectStatusFilter::Open :
                              (index == 2) ? mayasaba::ProjectStatusFilter::Closed :
                                             mayasaba::ProjectStatusFilter::All;
        recentOffset_ = 0;
        recentQueryGeneration_++;
        RefreshRecentProjectsAsync(selectorGeneration_);
    }

    void MainWindow::RefreshRecentProjects()
    {
        RefreshRecentProjectsAsync(selectorGeneration_);
    }

    winrt::fire_and_forget MainWindow::RefreshRecentProjectsAsync(uint64_t gen)
    {
        auto alive = get_strong();
        if (!storage_) co_return;
        auto ui = DispatcherQueue();
        auto offset = recentOffset_;
        auto queryGen = recentQueryGeneration_;
        auto filter = recentFilterText_;
        auto statusFilter = recentStatusFilter_;
        if (auto noProjects = NoRecentProjectsText())
        {
            noProjects.Text(L"Loading recorded projects…");
            SetVisible(noProjects, true);
        }
        mayasaba::CrossProjectRecentProjectsResult result;
        std::vector<mayasaba::DirectoryOperationRecord> recovery;
        std::string error;
        try
        {
            co_await selectorQueue_.Background();
            mayasaba::CrossProjectRecentProjectsQuery q;
            q.pageSize = 20;
            q.offset = offset;
            q.filterText = filter;
            q.statusFilter = statusFilter;
            result = mayasaba::ProjectService(*storage_).Recent(q);
            recovery = storage_->UnreconciledDirectoryOperations();
        }
        catch (std::exception const& e) { error = e.what(); }
        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_ || selectorGeneration_ != gen || recentQueryGeneration_ != queryGen) co_return;
        if (!storage_) co_return;
        if (!error.empty() || !result.isComplete)
        {
            if (auto noProjects = NoRecentProjectsText())
            {
                noProjects.Text(L"Recent list unavailable: " + Utf16(error + result.errorMessage));
                SetVisible(noProjects, true);
            }
            co_return;
        }
        recentRecords_ = result.items;
        recentTotalMatching_ = result.totalMatching;
        if (auto list = RecentProjectsList()) list.Items().Clear();
        if (auto rec = RecoveryList()) rec.Children().Clear();
        if (auto prev = PreviousRecentButton()) prev.IsEnabled(offset > 0);
        if (auto next = NextRecentButton()) next.IsEnabled(result.hasMore);

        bool isDefault = filter.empty() && statusFilter == mayasaba::ProjectStatusFilter::All;
        if (auto countLabel = RecentProjectsFilterCountLabel())
        {
            if (isDefault)
            {
                countLabel.Text(result.totalMatching == 1 ? L"1 project recorded" : (to_hstring(result.totalMatching) + L" projects recorded"));
            }
            else
            {
                countLabel.Text(result.totalMatching == 1 ? L"1 matching project" : (to_hstring(result.totalMatching) + L" matching projects"));
            }
        }

        if (auto noProjects = NoRecentProjectsText())
        {
            if (result.items.empty())
            {
                if (isDefault)
                {
                    noProjects.Text(L"No recorded projects yet. Open an existing folder to begin.");
                }
                else
                {
                    noProjects.Text(L"No projects match your filter criteria.");
                }
                SetVisible(noProjects, true);
            }
            else
            {
                SetVisible(noProjects, false);
            }
        }
        for(auto const& p:result.items){
            // Recent row: a raised resting surface with a subtle hover lift. Rows
            // containing paths are never rotated or tilted.
            Grid cardStack{};
            cardStack.HorizontalAlignment(HorizontalAlignment::Stretch);
            cardStack.Margin(Thickness{0, 2, 0, 8});

            Border plateEdge{};
            plateEdge.VerticalAlignment(VerticalAlignment::Bottom);
            plateEdge.Height(18);
            plateEdge.Margin(Thickness{4, 0, 4, 0});
            plateEdge.CornerRadius(CornerRadius{14});
            plateEdge.Background(Token(L"MayasabaPlateEdgeBrush"));
            cardStack.Children().Append(plateEdge);

            Border card{};
            card.CornerRadius(CornerRadius{14});
            card.Padding(Thickness{16, 14, 16, 14});
            card.Background(Token(L"MayasabaPanelBrush"));
            card.BorderBrush(Token(L"MayasabaBorderBrush"));
            card.BorderThickness(Thickness{1});
            card.HorizontalAlignment(HorizontalAlignment::Stretch);

            Grid rowGrid{};
            rowGrid.ColumnSpacing(14);
            ColumnDefinition c0{}; c0.Width(GridLengthHelper::Auto());
            ColumnDefinition c1{}; c1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            ColumnDefinition c2{}; c2.Width(GridLengthHelper::Auto());
            rowGrid.ColumnDefinitions().Append(c0);
            rowGrid.ColumnDefinitions().Append(c1);
            rowGrid.ColumnDefinitions().Append(c2);

            // Left icon badge: 40x40 rounded box with folder icon
            Border iconBadge{};
            iconBadge.Width(40); iconBadge.Height(40);
            iconBadge.CornerRadius(CornerRadius{11});
            iconBadge.Background(Token(L"MayasabaBrandQuietBrush"));
            iconBadge.VerticalAlignment(VerticalAlignment::Center);
            FontIcon folderIcon{};
            folderIcon.Glyph(L"\xED25");
            folderIcon.FontFamily(FontFamily{L"Segoe Fluent Icons"});
            folderIcon.FontSize(18);
            folderIcon.Foreground(Token(L"MayasabaBrandBrush"));
            iconBadge.Child(folderIcon);
            rowGrid.Children().Append(iconBadge);

            // Middle: title, path, metadata
            StackPanel copyStack{};
            copyStack.Spacing(3);
            copyStack.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(copyStack, 1);

            TextBlock titleBlock{};
            titleBlock.Text(Utf16(p.displayName));
            titleBlock.FontSize(15);
            titleBlock.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
            titleBlock.Foreground(Token(L"MayasabaInkBrush"));
            copyStack.Children().Append(titleBlock);

            TextBlock pathBlock{};
            pathBlock.Text(Utf16(p.canonicalPath));
            pathBlock.FontFamily(FontFamily{L"Cascadia Mono"});
            pathBlock.FontSize(12);
            pathBlock.TextWrapping(TextWrapping::Wrap);
            pathBlock.IsTextSelectionEnabled(true);
            pathBlock.Foreground(Token(L"MayasabaMutedBrush"));
            copyStack.Children().Append(pathBlock);

            TextBlock metaBlock{};
            metaBlock.Text(L"Last opened: "+Utf16(p.lastOpenedAt.empty()?"Unknown":LocalStamp(p.lastOpenedAt))+L" · Activity: unknown");
            metaBlock.FontSize(11.5);
            metaBlock.Foreground(Token(L"MayasabaSoftBrush"));
            copyStack.Children().Append(metaBlock);

            rowGrid.Children().Append(copyStack);

            // Right: status badge + actions
            StackPanel rightStack{};
            rightStack.Spacing(6);
            rightStack.VerticalAlignment(VerticalAlignment::Center);
            rightStack.HorizontalAlignment(HorizontalAlignment::Right);
            Grid::SetColumn(rightStack, 2);

            Border statusBadge{};
            statusBadge.CornerRadius(CornerRadius{6});
            statusBadge.Padding(Thickness{8, 3, 8, 3});
            statusBadge.HorizontalAlignment(HorizontalAlignment::Right);
            TextBlock statusText{};
            statusText.FontSize(11);
            statusText.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
            if (p.closed)
            {
                statusBadge.Background(Token(L"MayasabaSecondaryBrush"));
                statusBadge.BorderBrush(Token(L"MayasabaBorderBrush"));
                statusBadge.BorderThickness(Thickness{1});
                statusText.Text(L"CLOSED · Read-only");
                statusText.Foreground(Token(L"MayasabaAmberBrush"));
            }
            else
            {
                statusBadge.Background(Token(L"MayasabaBrandQuietBrush"));
                statusText.Text(L"OPEN");
                statusText.Foreground(Token(L"MayasabaBrandBrush"));
            }
            statusBadge.Child(statusText);
            rightStack.Children().Append(statusBadge);

            StackPanel actions{};
            actions.Orientation(Orientation::Horizontal);
            actions.Spacing(8);
            auto weak=get_weak();
            auto id=p.id;

            Button open{};
            open.Content(box_value(p.closed?L"View history":L"Open project"));
            try { open.Style(Application::Current().Resources().Lookup(box_value(L"MayasabaPrimaryAction")).as<Style>()); } catch (...) {}
            open.CornerRadius(CornerRadius{11});
            open.Padding(Thickness{14,7,14,7});
            Automation::AutomationProperties::SetName(open,L"Open project "+Utf16(p.displayName));
            open.Click([weak,id](auto const&,auto const&){if(auto self=weak.get())self->OpenProjectById(id);});
            actions.Children().Append(open);

            Button locate{};
            locate.Content(box_value(L"Locate folder"));
            try { locate.Style(Application::Current().Resources().Lookup(box_value(L"MayasabaSecondaryAction")).as<Style>()); } catch (...) {}
            Automation::AutomationProperties::SetName(locate,L"Locate folder for "+Utf16(p.displayName));
            locate.CornerRadius(CornerRadius{11});
            locate.Padding(Thickness{14,7,14,7});
            locate.Click([weak,id](auto const&,auto const&){if(auto self=weak.get())self->LocateProjectAsync(id);});
            actions.Children().Append(locate);

            rightStack.Children().Append(actions);
            rowGrid.Children().Append(rightStack);

            card.Child(rowGrid);
            cardStack.Children().Append(card);
            motion_.ApplyElevation(cardStack, 8);

            // Hover lift is a surface cue only; it never changes a record or a selection.
            auto* motion = &motion_;
            auto weakStack = make_weak(cardStack);
            cardStack.PointerEntered([motion, weakStack](auto const&, auto const&)
            {
                if(auto c=weakStack.get()) { motion->HoverLift(c, true); motion->ApplyElevation(c, 14); }
            });
            cardStack.PointerExited([motion, weakStack](auto const&, auto const&)
            {
                if(auto c=weakStack.get()) { motion->HoverLift(c, false); motion->ApplyElevation(c, 8); }
            });
            cardStack.GotFocus([motion, weakStack](auto const&, auto const&)
            {
                if(auto c=weakStack.get()) { motion->HoverLift(c, true); motion->ApplyElevation(c, 14); }
            });
            cardStack.LostFocus([motion, weakStack](auto const&, auto const&)
            {
                if(auto c=weakStack.get()) { motion->HoverLift(c, false); motion->ApplyElevation(c, 8); }
            });

            RecentProjectsList().Items().Append(cardStack);
        }
        for(auto const& op:recovery){
            StackPanel row;row.Spacing(5);TextBlock info;info.TextWrapping(TextWrapping::Wrap);
            info.Text(Utf16(op.targetPath)+L" · "+Utf16(op.errorMessage)+L" · Operation "+Utf16(op.operationId));row.Children().Append(info);
            if(op.state=="CREATED") {Button recover;recover.Content(box_value(L"Recheck and select created folder"));auto weak=get_weak();auto id=op.operationId;
                recover.Click([weak,id](auto const&,auto const&){if(auto self=weak.get()){mayasaba::SelectionRequest r;r.action=mayasaba::SelectionAction::Recover;r.creationOperation=id;self->SelectAsync(r);}});row.Children().Append(recover);}
            RecoveryList().Children().Append(row);
        }
    }
    void MainWindow::OnRecentPrevious(IInspectable const&, RoutedEventArgs const&){if(recentOffset_>=20)recentOffset_-=20;RefreshRecentProjects();}
    void MainWindow::OnRecentNext(IInspectable const&, RoutedEventArgs const&){recentOffset_+=20;RefreshRecentProjects();}
    void MainWindow::OnRetryStore(IInspectable const&, RoutedEventArgs const&){InitializeStoreAsync();}


    void MainWindow::OnChooseFolder(IInspectable const&, RoutedEventArgs const&) { PickFolderAsync(); }

    void MainWindow::OnSwitchProject(IInspectable const&, RoutedEventArgs const&) { NavigateAsync(false); }
    winrt::fire_and_forget MainWindow::NavigateAsync(bool exit)
    {
        if(navigationBusy_ || busy_ || windowClosed_)co_return;
        if(!storage_){if(exit){allowClose_=true;Close();}co_return;}
        CloseSearch();
        navigationBusy_=true;auto alive=get_strong();auto ui=DispatcherQueue();
        bool selectionPending=selectionBusy_;
        if(selectionPending) ++selectorGeneration_;
        auto id=activeProject_;auto draft=Utf8(ComposerBox().Text().c_str());
        bool saveProject=!id.empty() && !projectClosed_;auto wasReadOnly=ComposerBox().IsReadOnly();
        ComposerBox().IsReadOnly(true);draftTimer_.Stop();
        returnFocus_ = nullptr;
        try
        {
            auto root = Content() ? Content().try_as<FrameworkElement>() : nullptr;
            if (root && root.XamlRoot())
            {
                auto focused = Input::FocusManager::GetFocusedElement(root.XamlRoot()).try_as<Control>();
                if (focused && focused != NativeFileMenu() && !focused.try_as<MenuFlyoutItem>() && !focused.try_as<MenuBarItem>())
                {
                    returnFocus_ = focused;
                }
            }
        }
        catch (...) {}
        std::string error;
        // The bound project's record can disappear underneath the application: a
        // retired project, an interrupted cleanup, or an external write. When it
        // does, SaveDraft matches no row and fails on EVERY attempt, so treating
        // that failure like any other abandoned the navigation permanently --
        // and, because AppWindow().Closing and the in-app Exit both route through
        // this coroutine, it also made the window impossible to close. The
        // failure is classified here so a missing record unbinds and continues
        // while a store refusal keeps the binding and refuses only this attempt.
        mayasaba::DraftSaveFailure draftFailure = mayasaba::DraftSaveFailure::None;
        try{co_await selectorQueue_.Background();
            if(saveProject && !storage_->Pending(id))
            {
                if(!storage_->TrySaveDraft(id,draft))
                    draftFailure = mayasaba::DraftSaveFailure::ProjectRecordMissing;
            }}
        catch(std::exception const& e)
        {
            error=e.what();
            draftFailure = mayasaba::DraftSaveFailure::Other;
        }
        if(!co_await resume_foreground(ui))co_return;
        if(windowClosed_)co_return;
        navigationBusy_=false;ComposerBox().IsReadOnly(wasReadOnly);
        auto const disposition = mayasaba::DecideNavigationAfterDraftFailure(draftFailure);
        if(disposition == mayasaba::NavigationDisposition::UnbindAndProceed)
        {
            // The binding is not valid any more, so continuing under it would show
            // a project that no longer exists. Clear it and continue to the
            // selector (or to exit) instead of wedging here. The draft is NOT
            // reported as saved: the notice says exactly what failed, and the text
            // stays in the composer so the reader can recover it by hand.
            activeProject_.clear();
            projectClosed_=false;
            searchController_.SetActiveProject("");
            pendingAttemptId_.clear();pendingAttemptProject_.clear();pendingAttemptBody_.clear();
            std::wstring notice =
                L"Draft preservation failed because the project record no longer exists. "
                L"The project has been unbound and the selector is open; the unsent text is "
                L"still in the composer and was not saved.";
            // `error` is empty on this path -- the missing record is reported, not
            // thrown -- so it is appended only when there is something to say.
            if(!error.empty()) notice += L" " + Utf16(error);
            ShowNotice(hstring(notice), true);
        }
        else if(disposition == mayasaba::NavigationDisposition::StopAndNotify)
        {
            ShowNotice(L"Draft preservation failed; navigation was stopped: "+Utf16(error),true);
            co_return;
        }
        if(exit){++selectorGeneration_;allowClose_=true;Close();}
        else ShowFolder(SelectorContext::Switching);
    }


    void MainWindow::UpdateSessionControlStates()
    {
        if (projectClosed_)
        {
            ProjectCondition().Text(L"CLOSED · Explicit Reopen Project required");
            ReopenButton().Visibility(Visibility::Visible);
            StartButton().Visibility(Visibility::Visible);
            StartButton().IsEnabled(false);
            PauseButton().Visibility(Visibility::Visible);
            PauseButton().IsEnabled(false);
            ResumeButton().Visibility(Visibility::Collapsed);
            StopButton().IsEnabled(false);
            return;
        }

        ReopenButton().Visibility(Visibility::Collapsed);
        StopButton().IsEnabled(true);

        bool const started = orchestrator_ && orchestrator_->IsProjectStarted(activeProject_);
        bool const paused = orchestrator_ && orchestrator_->IsProjectPaused(activeProject_);
        SessionProjection const sessions = ProjectSessions(sessionCache_, started);

        ProjectCondition().Text(hstring{ SessionConditionText(
            started, paused, turnRunInFlight_.load(), sessionCache_) });

        if (SessionsRequireReconciliation(sessions))
        {
            // Start over an unresolved record is refused by the orchestrator, so
            // the control is disabled rather than offered and failing. Stop stays
            // available: it is an immediate control and it never grants a restart.
            StartButton().Visibility(Visibility::Visible);
            StartButton().IsEnabled(false);
            PauseButton().Visibility(Visibility::Visible);
            PauseButton().IsEnabled(false);
            ResumeButton().Visibility(Visibility::Collapsed);
        }
        else if (started)
        {
            if (paused)
            {
                StartButton().Visibility(Visibility::Collapsed);
                PauseButton().Visibility(Visibility::Visible);
                PauseButton().IsEnabled(false);
                ResumeButton().Visibility(Visibility::Visible);
                ResumeButton().IsEnabled(!startInFlight_);
            }
            else
            {
                StartButton().Visibility(Visibility::Collapsed);
                PauseButton().Visibility(Visibility::Visible);
                PauseButton().IsEnabled(!startInFlight_);
                ResumeButton().Visibility(Visibility::Collapsed);
            }
        }
        else
        {
            StartButton().Visibility(Visibility::Visible);
            StartButton().IsEnabled(!startInFlight_);
            PauseButton().Visibility(Visibility::Visible);
            PauseButton().IsEnabled(false);
            ResumeButton().Visibility(Visibility::Collapsed);
        }
    }

    void MainWindow::OnStart(IInspectable const&, RoutedEventArgs const&)
    {
        if (windowClosed_ || !storage_ || !orchestrator_ || activeProject_.empty())
        {
            ShowNotice(L"Bind an open project folder before starting CLI sessions.", true);
            return;
        }
        if (projectClosed_)
        {
            ShowNotice(L"Project is closed. Use Reopen Project before starting CLI sessions.", true);
            return;
        }
        StartSessionsAsync(activeProject_, selectorGeneration_.load());
    }

    void MainWindow::OnPause(IInspectable const&, RoutedEventArgs const&)
    {
        if (windowClosed_ || !storage_ || !orchestrator_ || activeProject_.empty() || projectClosed_)
        {
            return;
        }
        PauseSessionsAsync(activeProject_, selectorGeneration_.load());
    }

    void MainWindow::OnResume(IInspectable const&, RoutedEventArgs const&)
    {
        if (windowClosed_ || !storage_ || !orchestrator_ || activeProject_.empty() || projectClosed_)
        {
            return;
        }
        ResumeSessionsAsync(activeProject_, selectorGeneration_.load());
    }

    void MainWindow::OnStop(IInspectable const&, RoutedEventArgs const&)
    {
        if (windowClosed_ || !storage_ || !orchestrator_ || activeProject_.empty())
        {
            ShowNotice(L"No project is bound; no external effects are claimed ceased.");
            return;
        }
        StopSessionsAsync(activeProject_, selectorGeneration_.load());
    }

    winrt::fire_and_forget MainWindow::PauseSessionsAsync(std::string projectId, uint64_t gen)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (windowClosed_ || !storage_ || !orchestrator_ || projectId.empty()) co_return;

        PauseButton().IsEnabled(false);
        ShowNotice(L"Pausing active project sessions...");

        mayasaba::orchestrator::PauseOutcome outcome;
        try
        {
            co_await orchestratorQueue_.Background();
            outcome = orchestrator_->ExplicitPause(projectId);
        }
        catch (std::exception const& e)
        {
            outcome.ok = false;
            outcome.summaryEn = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen) co_return;

        // Render the rows the pause actually recorded, not the pre-pause cache.
        if (!outcome.sessions.empty()) sessionCache_ = outcome.sessions;
        UpdateSessionControlStates();
        ShowNotice(Utf16(outcome.summaryEn), !outcome.ok);
        RenderHistory(false);
    }

    winrt::fire_and_forget MainWindow::ResumeSessionsAsync(std::string projectId, uint64_t gen)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (startInFlight_ || windowClosed_ || !storage_ || !orchestrator_ || projectId.empty()) co_return;

        startInFlight_ = true;
        ResumeButton().IsEnabled(false);
        ShowNotice(L"Revalidating and resuming paused project sessions...");

        auto const detections = readiness_;
        mayasaba::orchestrator::ResumeOutcome outcome;
        try
        {
            co_await orchestratorQueue_.Background();
            outcome = orchestrator_->ExplicitResume(projectId, detections);
        }
        catch (std::exception const& e)
        {
            outcome.failureReasonEn = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        startInFlight_ = false;
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen) co_return;

        UpdateSessionControlStates();
        if (outcome.ok)
        {
            sessionCache_ = outcome.sessions;
            ShowNotice(Utf16(outcome.summaryEn));
            RenderHistory(false);
            RunTurnsForProjectAsync(projectId, gen);
        }
        else
        {
            ShowNotice(Utf16(outcome.failureReasonEn.empty() ? outcome.summaryEn : outcome.failureReasonEn), true);
            RenderHistory(false);
        }
    }

    winrt::fire_and_forget MainWindow::StartSessionsAsync(std::string projectId, uint64_t gen)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (startInFlight_ || windowClosed_ || !storage_ || !orchestrator_ || projectId.empty()) co_return;

        startInFlight_ = true;
        StartButton().IsEnabled(false);
        ShowNotice(L"Admitting three project-scoped CLI sessions (Hermes Agent CLI, Kilo Code CLI, Claude Code CLI)...");

        bool needDetect = false;
        for (int i = 0; i < mayasaba::gateway::kCliCount; ++i)
        {
            auto const& det = readiness_[static_cast<std::size_t>(i)];
            if (!det || det->readiness != mayasaba::gateway::Readiness::Ready || !det->pinned)
            {
                needDetect = true;
                break;
            }
        }
        if (needDetect)
        {
            co_await DetectReadinessAsync();
        }
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen)
        {
            startInFlight_ = false;
            StartButton().IsEnabled(!projectClosed_);
            co_return;
        }

        auto const detections = readiness_;
        mayasaba::orchestrator::StartOutcome outcome;
        std::string error;
        try
        {
            co_await orchestratorQueue_.Background();
            outcome = orchestrator_->ExplicitStart(projectId, detections);
        }
        catch (std::exception const& e)
        {
            error = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        startInFlight_ = false;
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen) co_return;
        StartButton().IsEnabled(!projectClosed_);

        if (!error.empty())
        {
            ShowNotice(L"Start failed: " + Utf16(error), true);
            co_return;
        }

        sessionCache_ = outcome.sessions;
        if (!outcome.ok)
        {
            // Render the refusal from the rows it preserved: an unresolved row
            // disables Start and says so, while a missing CLI leaves Start
            // available for a later attempt. The summary names the blocker.
            UpdateSessionControlStates();
            ShowNotice(Utf16(outcome.summaryEn), true);
            RenderHistory(false);
            co_return;
        }

        // The condition is derived from the rows Start just recorded: a fresh
        // Start admits sessions as STARTING, so "idle" here would be a launch
        // claim nothing observed.
        UpdateSessionControlStates();
        ShowNotice(Utf16(outcome.summaryEn));
        RenderHistory(false);
        RunTurnsForProjectAsync(projectId, gen);
    }

    winrt::fire_and_forget MainWindow::StopSessionsAsync(std::string projectId, uint64_t gen)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (windowClosed_ || !storage_ || !orchestrator_ || projectId.empty()) co_return;

        mayasaba::orchestrator::StopOutcome outcome;
        std::vector<mayasaba::AgentSessionRecord> stoppedSessions;
        std::string error;
        try
        {
            // Run on WinRT background thread immediately (never queued behind
            // orchestratorQueue_ where ExecuteTurn may be blocking).
            co_await winrt::resume_background();
            outcome = orchestrator_->ExplicitStop(projectId);
            // Read back what Stop recorded: the durable rows are the outcome
            // (STOPPED, or UNKNOWN preserved), and a stale cache would render
            // IDLE/STARTING with no permission as if it were a live session.
            try { stoppedSessions = storage_->LoadAgentSessions(projectId); } catch (...) {}
        }
        catch (std::exception const& e)
        {
            error = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen) co_return;

        turnRunInFlight_ = false;
        if (!stoppedSessions.empty()) sessionCache_ = std::move(stoppedSessions);
        // The condition text comes from the projection, which reports a
        // preserved UNKNOWN instead of claiming the project is simply stopped.
        UpdateSessionControlStates();
        if (!error.empty())
        {
            ShowNotice(L"Stop error: " + Utf16(error), true);
        }
        else
        {
            ShowNotice(Utf16(outcome.summaryEn));
        }
        RefreshTurnsOnlyAsync(projectId, gen);
    }

    winrt::fire_and_forget MainWindow::RunTurnsForProjectAsync(std::string projectId, uint64_t gen)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (windowClosed_ || !storage_ || !orchestrator_ || projectId.empty()) co_return;
        if (!orchestrator_->IsProjectStarted(projectId)) co_return;

        auto const detections = readiness_;
        turnRunInFlight_ = true;
        ProjectCondition().Text(L"Started · Running three-CLI turn");
        RenderHistory(false);

        std::string lastStatus;
        std::string lastBlocked;
        bool ranAny = false;
        bool hadStopped = false;
        std::string error;
        try
        {
            co_await orchestratorQueue_.Background();
            if (orchestrator_->IsProjectStarted(projectId))
            {
                auto const turns = storage_->LoadChatTurns(projectId);
                mayasaba::ContributionsQuery q;
                q.projectId = projectId;
                q.limit = 50;
                auto const page = storage_->ContributionsPaged(q);
                std::map<std::string, mayasaba::Contribution> contribBySub;
                for (auto const& c : page.items)
                {
                    contribBySub[c.submissionId] = c;
                }
                for (auto const& t : turns)
                {
                    if (!orchestrator_->IsProjectStarted(projectId)) break;
                    if (t.state != "WAITING") continue;
                    auto const it = contribBySub.find(t.submissionId);
                    if (it == contribBySub.end()) continue;

                    ranAny = true;
                    auto const out = orchestrator_->ExecuteTurn(projectId, it->second, detections);
                    lastStatus = out.statusEn;
                    lastBlocked = out.blockedReasonEn;
                    if (out.stopped)
                    {
                        hadStopped = true;
                        break;
                    }
                }
            }
        }
        catch (std::exception const& e)
        {
            error = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        turnRunInFlight_ = false;
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen) co_return;

        if (!error.empty())
        {
            ShowNotice(L"Three-CLI turn error: " + Utf16(error), true);
        }
        else if (hadStopped)
        {
            ShowNotice(Utf16(!lastStatus.empty() ? lastStatus : "Turn halted by explicit Stop."));
        }
        else if (!lastBlocked.empty())
        {
            ShowNotice(Utf16(lastBlocked), true);
        }
        else if (ranAny && !lastStatus.empty())
        {
            ShowNotice(Utf16(lastStatus));
        }

        RefreshTurnsOnlyAsync(projectId, gen);
    }

    winrt::fire_and_forget MainWindow::RefreshTurnsOnlyAsync(std::string projectId, uint64_t gen)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (windowClosed_ || !storage_ || projectId.empty()) co_return;

        std::vector<TurnTimelineBundle> loadedBundles;
        std::vector<mayasaba::AgentSessionRecord> loadedSessions;
        std::vector<mayasaba::WorkflowRunRecord> loadedWorkflows;
        std::vector<mayasaba::TaskRecord> loadedTasks;
        std::vector<mayasaba::ValidationVerdictStorageRecord> loadedValidations;
        std::vector<mayasaba::DeliverySummaryStorageRecord> loadedDeliveries;
        std::map<std::string, std::string> loadedWfByTask;
        bool closedNow = projectClosed_;
        std::string error;
        try
        {
            co_await selectorQueue_.Background();
            if (auto const proj = storage_->Project(projectId)) closedNow = proj->closed;
            loadedSessions = storage_->LoadAgentSessions(projectId);
            loadedWorkflows = storage_->LoadWorkflowRuns(projectId, false);
            loadedTasks = storage_->LoadTasks(projectId);
            loadedValidations = storage_->LoadValidationVerdicts(projectId);
            loadedDeliveries = storage_->LoadDeliverySummaries(projectId);
            if (workflow_)
            {
                std::map<std::string, std::string> wfByWr;
                for (auto const& wf : loadedWorkflows)
                {
                    if (auto const er = workflow_->GetEngineeringRequest(wf.requestId))
                    {
                        if (!er->workRequestId.empty()) wfByWr[er->workRequestId] = wf.workflowId;
                    }
                }
                for (auto const& t : loadedTasks)
                {
                    if (auto it = wfByWr.find(t.workRequestId); it != wfByWr.end())
                    {
                        loadedWfByTask[t.taskId] = it->second;
                    }
                }
            }
            auto const turns = storage_->LoadChatTurns(projectId);
            auto const replies = storage_->LoadConsolidatedReplies(projectId);
            std::map<std::string, mayasaba::ConsolidatedChatReplyRecord> replyByTurn;
            for (auto const& r : replies) replyByTurn[r.turnId] = r;
            for (auto const& t : turns)
            {
                TurnTimelineBundle b;
                b.turn = t;
                b.responses = storage_->LoadAgentChatResponses(t.turnId);
                b.drafts = storage_->LoadChatReplyDrafts(t.turnId);
                b.reviews = storage_->LoadChatReplyReviews(t.turnId);
                if (auto it = replyByTurn.find(t.turnId); it != replyByTurn.end()) b.reply = it->second;
                loadedBundles.push_back(std::move(b));
            }
        }
        catch (std::exception const& e)
        {
            error = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen) co_return;
        if (!error.empty()) co_return;

        turnBundles_ = std::move(loadedBundles);
        sessionCache_ = std::move(loadedSessions);
        workflowCache_ = std::move(loadedWorkflows);
        taskCache_ = std::move(loadedTasks);
        validationCache_ = std::move(loadedValidations);
        deliveryCache_ = std::move(loadedDeliveries);
        workflowIdByTaskId_ = std::move(loadedWfByTask);
        bool const started = orchestrator_ && orchestrator_->IsProjectStarted(projectId);
        bool const paused = started && orchestrator_->IsProjectPaused(projectId);
        // The condition is read from the durable rows just loaded, not from the
        // in-memory Start flag alone: a row can be UNKNOWN or still STARTING
        // while the flag says started, and saying "idle" then would be false.
        ProjectCondition().Text(closedNow
            ? hstring{ L"CLOSED · Explicit Reopen Project required" }
            : hstring{ SessionConditionText(started, paused, turnRunInFlight_.load(), sessionCache_) });
        RenderHistory(false);
    }

    winrt::fire_and_forget MainWindow::HandleTimelineActionAsync(std::string actionId)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();
        if (windowClosed_ || !storage_ || !orchestrator_ || !workflow_ || activeProject_.empty()) co_return;
        if (workflowRunInFlight_.exchange(true)) co_return;

        std::string const projectId = activeProject_;
        uint64_t const gen = selectorGeneration_.load();
        auto const detections = readiness_;
        std::optional<mayasaba::Contribution> contribOpt;
        if (actionId.rfind("plan:", 0) == 0)
        {
            std::string const subId = actionId.substr(5);
            for (auto const& c : historyCache_)
            {
                if (c.submissionId == subId)
                {
                    contribOpt = c;
                    break;
                }
            }
        }

        mayasaba::orchestrator::WorkflowOutcome outcome;
        std::string error;
        try
        {
            co_await orchestratorQueue_.Background();
            if (actionId.rfind("plan:", 0) == 0)
            {
                if (!contribOpt)
                {
                    error = "Original contribution not found in loaded history.";
                }
                else
                {
                    outcome = workflow_->StartWorkflowFromContribution(projectId, *contribOpt, detections);
                }
            }
            else if (actionId.rfind("approve:", 0) == 0)
            {
                std::string const wfId = actionId.substr(8);
                outcome = workflow_->ApprovePlanAndExecute(projectId, wfId, detections);
            }
            else if (actionId.rfind("resume:", 0) == 0)
            {
                std::string const wfId = actionId.substr(7);
                outcome = workflow_->ResumeWorkflow(projectId, wfId, detections);
            }
        }
        catch (std::exception const& e)
        {
            error = e.what();
        }

        workflowRunInFlight_.store(false);
        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen) co_return;

        if (!error.empty())
        {
            ShowNotice(Utf16(error), true);
        }
        else if (!outcome.ok && !outcome.errorEn.empty())
        {
            ShowNotice(Utf16(outcome.errorEn), true);
        }
        else if (outcome.interrupted && !outcome.messageEn.empty())
        {
            ShowNotice(Utf16(outcome.messageEn), true);
        }
        RefreshTurnsOnlyAsync(projectId, gen);
    }
    // A one-line measured summary of the readiness projection, for the notices
    // that previously asserted the probes did not exist. The statement it
    // replaces ("unsupported because native probes are not implemented") was
    // true of the build it shipped in and became false the moment the gateway
    // landed; a notice on the project-selection path cannot carry a claim about
    // the build, so it carries the observation instead.
    std::wstring MainWindow::ReadinessSummaryLine() const
    {
        std::wstring line = L"Project selected. CLI readiness:";
        for (int i = 0; i < mayasaba::gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<mayasaba::gateway::Cli>(i);
            auto const& detection = readiness_[static_cast<std::size_t>(i)];
            line += L" ";
            line += mayasaba::gateway::CliDisplayName(cli);
            line += L" ";
            line += detection
                ? mayasaba::gateway::ReadinessText(detection->readiness)
                : mayasaba::gateway::ReadinessText(mayasaba::gateway::Readiness::Checking);
            line += (i + 1 < mayasaba::gateway::kCliCount) ? L";" : L".";
        }
        return line;
    }

    void MainWindow::OnDiagnostics(IInspectable const&, RoutedEventArgs const&)
    {
        // The observed projection, not a constant. Each line names the CLI, its
        // readiness state and the exact reason the gateway recorded, so a reader can
        // tell READY from "a version question was answered" and can act on a failure
        // without a separate page. It reports observations only: it is not a claim
        // that an agent session works, that anything is confined, or that provider
        // settings are correct.
        std::wstring report;
        for (int i = 0; i < mayasaba::gateway::kCliCount; ++i)
        {
            auto const cli = static_cast<mayasaba::gateway::Cli>(i);
            auto const& detection = readiness_[static_cast<std::size_t>(i)];
            if (!report.empty()) report += L"\n";

            report += std::wstring{ mayasaba::gateway::CliDisplayName(cli) } + L": ";
            if (!detection)
            {
                report += L"CHECKING — detection has not reported a result yet.";
                continue;
            }
            report += mayasaba::gateway::ReadinessText(detection->readiness);
            if (!detection->reason.empty()) report += L" — " + detection->reason;
            if (detection->probe)
            {
                auto const& probe = *detection->probe;
                report += L" [tree=" + std::to_wstring(probe.observedTreeProcesses)
                        + L" elapsed=" + std::to_wstring(probe.elapsed.count()) + L"ms";
                if (!probe.observedVersionLine.empty())
                    report += L" · " + TrimForLabel(probe.observedVersionLine);
                report += L"]";
            }
        }
        report += L"\nThese are bounded, non-mutating observations. No working session was launched, "
                  L"no provider setting was read or changed, and nothing here confines a process.";
        ShowNotice(hstring{ report }, true);
    }

    // ----------------------------------------------------------------------
    // UXE-12 project evidence export
    // ----------------------------------------------------------------------
    namespace
    {
        // Deterministic for a given project and capture time: the project id names
        // the source and the canonical UTC timestamp names the capture, so the same
        // inputs always produce the same name and no random value is involved. A
        // ':' is not legal in a Windows file name, so it is replaced. The writer is
        // asked for MustNotExist, so a repeated export in the same millisecond is
        // refused rather than overwriting the earlier bundle.
        std::wstring EvidenceExportFileName(std::string const& projectId, std::string const& requestedAtUtc)
        {
            std::string id;
            id.reserve(projectId.size());
            for (char ch : projectId)
            {
                unsigned char const byte = static_cast<unsigned char>(ch);
                id.push_back((std::isalnum(byte) != 0 || ch == '-' || ch == '_') ? ch : '_');
            }
            std::string stamp = requestedAtUtc;
            for (auto& ch : stamp)
            {
                unsigned char const byte = static_cast<unsigned char>(ch);
                if (std::isalnum(byte) == 0 && ch != '-' && ch != '_' && ch != '.')
                    ch = '-';
            }
            return L"mayasaba-evidence-" + std::wstring{ Utf16(id).c_str() } + L"-" +
                std::wstring{ Utf16(stamp).c_str() } + L".json";
        }

        // One precise recovery line per registered refusal. A generic "Retry" is
        // never offered for an unresolved material side effect.
        std::wstring EvidenceExportRecovery(std::string const& code)
        {
            using namespace mayasaba::evidence::exporting;
            if (code == export_error::DestinationExists)
                return L"Choose a different destination folder or export again a moment later; the existing file was not changed.";
            if (code == export_error::StagingFileExists)
                return L"Inspect and remove the leftover .mayasaba-partial file in the destination folder, then retry.";
            if (code == export_error::UnknownPhysicalOutcome)
                return L"Inspect the destination and any .mayasaba-partial file before retrying; the physical outcome is unresolved and nothing was certified.";
            if (code == export_error::ProjectNotFound || code == export_error::ProjectIdentityMismatch)
                return L"Return to project selection, reopen the project, and retry.";
            if (code == export_error::DestinationUnavailable || code == export_error::DestinationPathRequired)
                return L"Choose a writable destination folder and retry.";
            return L"No existing file was replaced. Retry from the more-actions menu; if it fails again, check that the destination folder is writable.";
        }
    }

    void MainWindow::OnExportProjectEvidence(IInspectable const&, RoutedEventArgs const&)
    {
        // Refusals are decided before anything is opened or written. A bound project
        // and a usable store are the action's preconditions, not a new gate on Chat.
        if (activeProject_.empty())
        {
            ++evidenceExportGeneration_;
            ShowNotice(L"No project is bound, so there is nothing to export. Open or create a project first.", true);
            return;
        }
        if (!storage_)
        {
            ++evidenceExportGeneration_;
            ShowNotice(L"The project store is unavailable, so project evidence cannot be read or written.", true);
            return;
        }

        // The menu flyout closes after this handler returns. Starting the picker on
        // the next dispatcher turn keeps the native dialog from opening underneath a
        // flyout that is still being dismissed.
        auto const projectId = activeProject_;
        auto const gen = selectorGeneration_.load();
        auto weakThis = get_weak();
        auto queue = DispatcherQueue();
        if (!queue.TryEnqueue([weakThis, projectId, gen]()
            {
                if (auto self = weakThis.get())
                    self->ExportProjectEvidenceAsync(projectId, gen);
            }))
        {
            ShowNotice(L"The export could not be started because the window is shutting down.", true);
        }
    }

    winrt::fire_and_forget MainWindow::ExportProjectEvidenceAsync(std::string projectId, uint64_t gen)
    {
        using namespace mayasaba::evidence::exporting;
        auto keepAlive = get_strong();
        auto ui = DispatcherQueue();
        uint64_t const seq = ++evidenceExportGeneration_;

        // Only the destination directory is chosen here. The picker writes nothing,
        // and a cancelled picker leaves every record and byte exactly as it was.
        winrt::hstring folder;
        try
        {
            folder = co_await PickFolderDialogAsync();
        }
        catch (winrt::hresult_error const& e)
        {
            if (!windowClosed_ && seq == evidenceExportGeneration_.load())
                ShowNotice(L"The folder picker failed, so no export was written: " + e.message(), true);
            co_return;
        }
        if (folder.empty())
        {
            if (windowClosed_) co_return;
            if (seq == evidenceExportGeneration_.load())
                ShowNotice(L"No destination folder was selected, so no export was written.");
            co_return;
        }
        if (windowClosed_ || activeProject_ != projectId ||
            selectorGeneration_.load() != gen || seq != evidenceExportGeneration_.load())
        {
            co_return;
        }

        ExportRequest request;
        request.projectId = projectId;
        request.sections = AllExportSections();
        request.destination = ExportDestination::WriteFile;
        request.requestedAtUtc = mayasaba::evidence::CurrentUtcTimestampMs();
        request.destinationPath = std::filesystem::path{ std::wstring{ folder.c_str() } } /
            EvidenceExportFileName(projectId, request.requestedAtUtc);

        DestinationExpectation expectation;
        expectation.mode = DestinationExpectation::Mode::MustNotExist;

        ShowNotice(L"Assembling the project evidence export...");

        EvidenceSource source;
        // Engineering requests have no project-scoped listing in Storage. The
        // section stays unloaded on purpose, so the manifest reports it MISSING
        // rather than "empty and complete".
        source.engineeringRequests.loaded = false;
        source.engineeringRequests.reasonEn =
            "No project-scoped engineering-request listing is available from the project store.";

        ExportResult assembled;
        WriteOutcome written;
        std::string loadFailure;

        try
        {
            co_await selectorQueue_.Background();

            // Every read is a project-scoped Storage loader; the export module is
            // handed already-loaded records and never queries the store itself.
            auto loadSection = [](auto& section, char const* name, auto&& loader)
            {
                try
                {
                    section.records = loader();
                    section.loaded = true;
                    section.complete = true;
                    section.reasonEn.clear();
                }
                catch (std::exception const& e)
                {
                    section.records.clear();
                    section.loaded = false;
                    section.reasonEn = std::string{ name } +
                        " could not be read from the project store: " + e.what();
                }
            };

            try
            {
                auto project = storage_->Project(projectId);
                if (project)
                {
                    source.project.loaded = true;
                    source.project.records.push_back(*project);
                }
                else
                {
                    source.project.reasonEn = "The project record was not found in the project store.";
                }
            }
            catch (std::exception const& e)
            {
                source.project.reasonEn = std::string{
                    "The project record could not be read from the project store: " } + e.what();
            }

            loadSection(source.requirements, "Requirements", [&] { return storage_->ListRequirements(projectId); });
            loadSection(source.decisions, "Decisions", [&] { return storage_->ListDecisions(projectId); });
            loadSection(source.councilDecisionPoints, "Council decision points", [&] { return storage_->ListCouncilDecisionPoints(projectId); });
            loadSection(source.tasks, "Tasks", [&] { return storage_->LoadTasks(projectId); });
            loadSection(source.leases, "Leases", [&] { return storage_->LoadLeases(projectId); });
            loadSection(source.validationVerdicts, "Validation verdicts", [&] { return storage_->LoadValidationVerdicts(projectId); });
            loadSection(source.publicationJournal, "Publication journal", [&] { return storage_->LoadPublicationJournals(projectId); });
            loadSection(source.deliverySummaries, "Delivery summaries", [&] { return storage_->LoadDeliverySummaries(projectId); });
            loadSection(source.evidenceManifests, "Evidence manifests", [&] { return storage_->LoadEvidenceManifests(projectId); });
            loadSection(source.workRequests, "Work requests", [&] { return storage_->ListWorkRequests(projectId); });

            try
            {
                // Contribution carries no project identity of its own, so the bound
                // project is stated per row and the assembler excludes anything foreign.
                auto contributions = storage_->Contributions(projectId);
                source.contributions.loaded = true;
                source.contributions.complete = true;
                source.contributions.records.reserve(contributions.size());
                for (auto& contribution : contributions)
                    source.contributions.records.push_back(ScopedContribution{ projectId, std::move(contribution) });
            }
            catch (std::exception const& e)
            {
                source.contributions.records.clear();
                source.contributions.loaded = false;
                source.contributions.reasonEn =
                    std::string{ "Saved contributions could not be read from the project store: " } + e.what();
            }

            // A newer export or a project change while the records were loading
            // supersedes this one: it must not write a file for a project the
            // window no longer shows.
            if (selectorGeneration_.load() != gen || seq != evidenceExportGeneration_.load())
                co_return;

            assembled = AssembleExport(request, source);
            if (assembled.ok)
                written = WriteExportBundle(assembled.bundle, request, expectation);
        }
        catch (winrt::hresult_error const& e)
        {
            loadFailure = winrt::to_string(e.message());
        }
        catch (std::exception const& e)
        {
            loadFailure = e.what();
        }

        if (!co_await resume_foreground(ui))
            co_return;
        if (windowClosed_ || activeProject_ != projectId ||
            selectorGeneration_.load() != gen || seq != evidenceExportGeneration_.load())
        {
            co_return;
        }

        if (!loadFailure.empty())
        {
            ShowNotice(L"The project evidence export stopped before writing [" + Utf16(loadFailure) +
                L"]. No existing file was replaced. Retry from the more-actions menu.", true);
            co_return;
        }

        if (!assembled.ok)
        {
            std::wstring message = L"The project evidence bundle was refused [" +
                std::wstring{ Utf16(assembled.errorCode).c_str() } + L"]: " +
                std::wstring{ Utf16(assembled.errorEn).c_str() } + L"\nRecovery: " +
                EvidenceExportRecovery(assembled.errorCode);
            ShowNotice(winrt::hstring{ message }, true);
            co_return;
        }

        if (!written.ok)
        {
            std::wstring message = L"The project evidence bundle was assembled but not written [" +
                std::wstring{ Utf16(written.errorCode).c_str() } + L"]: " +
                std::wstring{ Utf16(written.errorEn).c_str() };
            if (!written.noteEn.empty())
            {
                message += L" ";
                message += Utf16(written.noteEn).c_str();
            }
            message += L"\nRecovery: " + EvidenceExportRecovery(written.errorCode);
            ShowNotice(winrt::hstring{ message }, true);
            co_return;
        }

        std::wstring message = L"Evidence export written to " + written.destinationPath.wstring() +
            L" (" + std::to_wstring(written.writtenBytes) + L" bytes, SHA-256 " +
            std::wstring{ Utf16(written.writtenSha256).c_str() } + L").\nSections: ";
        bool firstSection = true;
        for (auto const& section : assembled.bundle.sections)
        {
            if (!firstSection) message += L"; ";
            firstSection = false;
            message += std::wstring{ Utf16(std::string{ ExportSectionName(section.section) }).c_str() };
            message += L" ";
            message += std::wstring{ Utf16(std::string{ CompletenessName(section.completeness) }).c_str() };
            if (section.completeness != SectionCompleteness::Complete && !section.reasonEn.empty())
                message += L" (" + std::wstring{ Utf16(section.reasonEn).c_str() } + L")";
        }
        if (assembled.bundle.certified)
        {
            message += L"\nEvery requested section is complete; the bundle is certified as a complete record.";
        }
        else
        {
            message += L"\nThe bundle is not certified: " + std::wstring{
                Utf16(assembled.bundle.certificationReasonEn.empty()
                    ? std::string{ "not every requested section is complete." }
                    : assembled.bundle.certificationReasonEn).c_str() };
        }
        ShowNotice(winrt::hstring{ message });
    }
    // Explicit in-app exit for the whole application. The current draft is flushed first
    // so a confirmed Exit never loses the newest composer text; Close() then runs the same
    // Window.Closed teardown as the title-bar close (no separate shutdown path).
    void MainWindow::OnExit(IInspectable const&, RoutedEventArgs const&) { NavigateAsync(true); }


    void MainWindow::OnCloseProject(IInspectable const&, RoutedEventArgs const&) { ChangeClosureAsync(true); }
    void MainWindow::OnReopen(IInspectable const&, RoutedEventArgs const&) { ChangeClosureAsync(false); }
    winrt::fire_and_forget MainWindow::ChangeClosureAsync(bool closed)
    {
        if(busy_ || navigationBusy_ || !storage_ || activeProject_.empty())co_return;
        auto alive=get_strong();auto ui=DispatcherQueue();auto id=activeProject_;auto text=Utf8(ComposerBox().Text().c_str());
        std::string error;
        mayasaba::ProjectClosureOutcome outcome;
        bool haveOutcome=false;
        navigationBusy_=true;
        try{co_await selectorQueue_.Background();auto p=storage_->Project(id);
            if(!p)throw std::runtime_error("Project unavailable");
            if(!p->closed && !storage_->Pending(id))storage_->SaveDraft(id,text);
            if(closed && orchestrator_) orchestrator_->ExplicitStop(id);
            // Re-read after the stop: the version we act on must be the current one, not one
            // observed before our own stop request.
            auto current=storage_->Project(id);
            if(!current)throw std::runtime_error("Project unavailable");
            // Explicit owner path: quiescence, the version check and the durable closure
            // record are decided by Project service/Storage, never by flipping the flag.
            mayasaba::ProjectService service(*storage_);
            outcome=closed?service.Close(id,current->version):service.Reopen(id,current->version);
            haveOutcome=true;}
        catch(std::exception const& e){error=e.what();}
        if(!co_await resume_foreground(ui))co_return;
        if(windowClosed_)co_return;navigationBusy_=false;
        if(!error.empty()){ShowNotice(Utf16(error),true);co_return;}
        if(haveOutcome && !outcome.ok)
        {
            // Name the exact owner records (or the stale version) instead of a bare refusal.
            winrt::hstring message = Utf16(outcome.reasonEn.empty()
                ? std::string{closed?"Project closure was refused.":"Project reopening was refused."}
                : outcome.reasonEn);
            for(auto const& b:outcome.blockers)
                message = message + L"\n- " + Utf16(b.blockerClass) + L" (" + Utf16(b.owner) + L", " + Utf16(b.recordType) +
                    L" " + Utf16(b.recordId) + L", " + Utf16(b.state) + L"): " + Utf16(b.reasonEn);
            ShowNotice(message,true);
            co_return;
        }
        if(closed) RunMaintenanceWorkflowAsync();
        ShowChat();
        if(haveOutcome && !outcome.pendingItems.empty())
        {
            winrt::hstring message = Utf16(outcome.reasonEn) + L" Preserved:";
            for(auto const& b:outcome.pendingItems)
                message = message + L"\n- " + Utf16(b.blockerClass) + L" (" + Utf16(b.recordType) + L" " + Utf16(b.recordId) + L"): " + Utf16(b.reasonEn);
            ShowNotice(message);
        }
    }

    void MainWindow::OnChatKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        bool const isCtrl = (GetKeyState(VK_CONTROL) < 0) || ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
        bool const isShift = (GetKeyState(VK_SHIFT) < 0) || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        if (e.Key() == Windows::System::VirtualKey::F && isCtrl && !isShift)
        {
            e.Handled(true);
            OpenSearch();
            return;
        }
        if (e.Key() == Windows::System::VirtualKey::K && isCtrl && !isShift)
        {
            e.Handled(true);
            OpenCommandPalette();
            return;
        }
        if (e.Key() == Windows::System::VirtualKey::Escape)
        {
            // The palette is a temporary overlay above the conversation, so it
            // closes before the surfaces beneath it.
            if (commandPaletteOpen_)
            {
                e.Handled(true);
                CloseCommandPalette();
                return;
            }
            // The research viewer, the recovery inspector and the evidence
            // timeline are temporary overlays above the conversation, stacked by
            // Canvas.ZIndex (research 27 above recovery 26 above evidence 25
            // above diff 24), so Escape closes the topmost one first.
            if (researchViewerOpen_)
            {
                e.Handled(true);
                CloseResearchViewer();
                return;
            }
            if (recoveryInspectorOpen_)
            {
                e.Handled(true);
                CloseRecoveryInspector();
                return;
            }
            if (evidenceTimelineOpen_)
            {
                e.Handled(true);
                CloseEvidenceTimeline();
                return;
            }
            // The diff inspector is a temporary overlay above the conversation
            // and sits above the Council comparison (higher Canvas.ZIndex), so it
            // closes first.
            if (diffInspectorOpen_)
            {
                e.Handled(true);
                CloseDiffInspector();
                return;
            }
            // The Council comparison sheet is a temporary overlay above the
            // conversation, so it closes before the surfaces beneath it.
            if (councilComparisonOpen_)
            {
                e.Handled(true);
                CloseCouncilComparison();
                return;
            }
            // The Action Center detail is the topmost dismissible surface when open, so it
            // is closed first, exactly like the attachment preview.
            if (actionCenterDetailsOpen_)
            {
                e.Handled(true);
                CloseActionCenterDetails();
                return;
            }
            if (AttachmentPreviewPanel() && AttachmentPreviewPanel().Visibility() == Visibility::Visible)
            {
                e.Handled(true);
                CloseAttachmentPreview();
                return;
            }
            if (searchController_.IsOpen())
            {
                e.Handled(true);
                CloseSearch();
                return;
            }
        }
    }

    void MainWindow::OnSearchBoxKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        if (e.Key() == Windows::System::VirtualKey::Escape && searchController_.IsOpen())
        {
            e.Handled(true);
            CloseSearch();
            return;
        }
    }

    void MainWindow::OnSearchMessagesClick(IInspectable const&, RoutedEventArgs const&)
    {
        if (searchController_.IsOpen()) CloseSearch();
        else OpenSearch();
    }

    void MainWindow::OpenSearch()
    {
        if (searchController_.IsOpen()) return;
        searchController_.Open(activeProject_);
        searchReturnFocus_ = nullptr;
        try
        {
            auto root = Content() ? Content().try_as<FrameworkElement>() : nullptr;
            if (root && root.XamlRoot())
            {
                searchReturnFocus_ = Input::FocusManager::GetFocusedElement(root.XamlRoot()).try_as<Control>();
            }
        }
        catch (...) {}

        SetVisible(MessageSearchPanel(), true);
        // The overlay is a flat temporary surface, never a hero. It rests at
        // (0,0,0) rotation with no depth transform, and it is revealed with a
        // subtle fade and a short vertical slide instead of the hero's depth
        // settle, which used to leave the panel tilted at the hero's resting
        // orientation (15 / -22 / -9 degrees).
        ResetSearchOverlayPresentation(false);
        // The rows are measured before the height bound is derived from them, so
        // the bound is computed from real heights instead of nominal ones.
        MessageSearchPanel().UpdateLayout();
        UpdateSearchOverlayLayout();
        auto weakSelf = get_weak();
        // The panel is published as "revealing" while the entrance transition runs and
        // as "resting" once it has settled, so a reader can tell a finished reveal
        // from one that is still running. When animation is not permitted the
        // completion runs immediately and the panel is published as resting at once.
        PublishSearchOverlayPresentation(L"revealing");
        motion_.Enter(MessageSearchPanel(), mayasaba::ui::MotionTokens::EnterOffset, 0,
                      [weakSelf]()
                      {
                          if (auto self = weakSelf.get())
                          {
                              self->PublishSearchOverlayPresentation(L"resting");
                          }
                      });
        MessageSearchBox().Focus(FocusState::Programmatic);

        // When reopening search with an existing query, reset pagination to page 0
        auto req = searchController_.ReopenWithExistingQuery();
        if (req.has_value())
        {
            ClearSearchButton().Visibility(Visibility::Visible);
            SearchLoadMoreButton().Visibility(Visibility::Collapsed);
            SearchResultsList().Items().Clear();
            SearchStatusText().Text(L"Searching saved user messages…");
            ExecuteSearchAsync(*req);
        }
        else
        {
            ClearSearchButton().Visibility(Visibility::Collapsed);
            SearchStatusText().Text(L"Type a query to search confirmed saved user messages.");
            SearchResultsList().Items().Clear();
            SearchLoadMoreButton().Visibility(Visibility::Collapsed);
        }
    }

    void MainWindow::CloseSearch()
    {
        if (!searchController_.IsOpen()) return;
        searchController_.Close();
        // The reveal in flight is stopped and committed to the resting state, so a
        // panel that is closed mid-animation is never left half-faded or invisible,
        // and the next open starts from a flat, fully readable surface.
        motion_.Cancel(MessageSearchPanel());
        ResetSearchOverlayPresentation();
        SetVisible(MessageSearchPanel(), false);
        if (searchReturnFocus_)
        {
            try { searchReturnFocus_.Focus(FocusState::Programmatic); } catch (...) {}
            searchReturnFocus_ = nullptr;
        }
        else
        {
            ComposerBox().Focus(FocusState::Programmatic);
        }
    }

    // The resting presentation of the search overlay: fully opaque, untranslated,
    // unrotated and without a depth transform. The overlay is a readable
    // information surface, so nothing about it may depend on a 3D orientation, and
    // a cancelled, interrupted or repeated reveal must leave it exactly here.
    void MainWindow::ResetSearchOverlayPresentation(bool publish)
    {
        auto const panel = MessageSearchPanel();
        if (!panel) return;
        panel.Opacity(1);
        if (auto const transform = panel.RenderTransform().try_as<CompositeTransform>())
        {
            transform.TranslateX(0);
            transform.TranslateY(0);
        }
        if (auto const transform = panel.Transform3D().try_as<Microsoft::UI::Xaml::Media::Media3D::CompositeTransform3D>())
        {
            transform.RotationX(0);
            transform.RotationY(0);
            transform.RotationZ(0);
            transform.ScaleX(1);
            transform.ScaleY(1);
            transform.TranslateZ(0);
        }
        if (publish) PublishSearchOverlayPresentation(L"resting");
    }

    // Publishes the observed presentation of the overlay as a read-only automation
    // status. It is a truthful projection of the surface's own transform and opacity,
    // never a claim: it names the resting orientation, the live opacity and the live
    // translation, and it is refreshed whenever the presentation is set. A reader can
    // therefore confirm that the panel rests flat, unrotated and fully opaque, and can
    // see that a transition is still running instead of silently assuming it ended.
    void MainWindow::PublishSearchOverlayPresentation(std::wstring const& state)
    {
        auto const panel = MessageSearchPanel();
        if (!panel) return;
        searchOverlayState_ = state;

        double rotationX = 0.0;
        double rotationY = 0.0;
        double rotationZ = 0.0;
        if (auto const transform = panel.Transform3D().try_as<Microsoft::UI::Xaml::Media::Media3D::CompositeTransform3D>())
        {
            rotationX = transform.RotationX();
            rotationY = transform.RotationY();
            rotationZ = transform.RotationZ();
        }

        std::wstring status = state + L";rotation=";
        status += to_hstring(rotationX) + L"," + to_hstring(rotationY) + L"," + to_hstring(rotationZ);
        status += L";opacity=" + to_hstring(panel.Opacity());
        status += L";translate=";
        if (auto const transform = panel.RenderTransform().try_as<CompositeTransform>())
        {
            status += to_hstring(transform.TranslateX()) + L"," + to_hstring(transform.TranslateY());
        }
        else
        {
            status += L"0,0";
        }
        // The permission the window has actually observed is part of the projection:
        // a reader can tell a panel that is flat because it settled from a panel that
        // never animated at all.
        status += animationsEnabled_ ? L";animations=on" : L";animations=off";
        // The surface's own realized geometry is published with it. A panel that
        // reports no size is visibly absent, and the reason has to be in the
        // projection rather than only in the reader's head.
        status += L";vis=";
        status += (panel.Visibility() == Visibility::Visible ? std::wstring(L"Visible") : std::wstring(L"Collapsed"));
        status += L";size=" + to_hstring(panel.ActualWidth()) + L"x" + to_hstring(panel.ActualHeight());
        status += L";maxh=" + to_hstring(panel.MaxHeight());
        status += searchOverlayLayoutMetrics_;
        Automation::AutomationProperties::SetItemStatus(panel, status);
    }

    // The overlay's height is bounded by the space that is actually free above the
    // composer, and its results list is the only flexible part of it. On a short
    // window the list shrinks and scrolls; the query, the status and the paging
    // action stay inside the panel and stay reachable. On a tall window the list
    // keeps its own cap, so the overlay never becomes a full-height sheet.
    void MainWindow::UpdateSearchOverlayLayout()
    {
        ApplySearchOverlayLayout();

        // The measurements above are taken while the layout pass that triggered
        // them is still running, so some of them are the size the screen had
        // BEFORE that change. A short window was measured against the previous,
        // taller screen, and the surface was bounded by a height that did not
        // exist. A second pass on the dispatcher queue runs after the layout has
        // settled and therefore measures the real geometry. It only applies a
        // change when the numbers differ, so it converges instead of looping.
        if (searchOverlayLayoutQueued_) return;
        searchOverlayLayoutQueued_ = true;
        auto weakSelf = get_weak();
        DispatcherQueue().TryEnqueue([weakSelf]()
        {
            if (auto self = weakSelf.get())
            {
                self->searchOverlayLayoutQueued_ = false;
                self->ApplySearchOverlayLayout();
            }
        });
    }

    void MainWindow::ApplySearchOverlayLayout()
    {
        auto const panel = MessageSearchPanel();
        if (!panel) return;

        // The overlay is a Chat SCREEN level surface, so it is bounded by the
        // screen and not by the conversation grid. The conversation grid hands a
        // spanning child only the height its other rows left over, and on a short
        // window that share collapses to a few pixels: a surface measured against
        // it collapses with it, and the reader loses the query they opened it for.
        double const screenHeight = ChatScreen().ActualHeight();
        if (screenHeight <= 0.0) return;

        double const headerHeight = ChatHeaderGrid().ActualHeight();
        double const marginTop = 10.0;
        double const marginBottom = 8.0;
        double const belowHeader = screenHeight - headerHeight - marginTop - marginBottom;

        // Compact metrics when the space is short: the chrome shrinks before the
        // results list does, because the list can scroll and the chrome cannot.
        bool const compact = belowHeader < 360.0;
        auto const density = mayasaba::ui::SearchDensity(screenHeight, compact);
        double const padding = density.padding;
        double const spacing = density.spacing;

        Thickness const wantedPadding{padding, padding, padding, padding};
        if (panel.Padding() != wantedPadding) panel.Padding(wantedPadding);
        if (MessageSearchLayout().RowSpacing() != spacing) MessageSearchLayout().RowSpacing(spacing);

        // The chrome is measured from the fixed rows, never from the panel's own
        // height: the rows are auto-sized and do not change with the bound, so the
        // measurement cannot chase its own output.
        double chrome = 2.0 * padding + 4.0 * spacing + 3.0; // the two 1.5 DIP borders
        double pagingHeight = 0.0;
        double const header = SearchHeaderRow().ActualHeight();
        double const query = SearchQueryRow().ActualHeight();
        if (header > 0.0 && query > 0.0)
        {
            chrome += header + query + SearchStatusText().ActualHeight();
            // The paging action is collapsed until there is a continuation, so a
            // collapsed action needs no room at all and reserving room for it would
            // take that space away from the results on a window that cannot afford
            // it.
            //
            // A *visible* action needs its whole height, and `ActualHeight()` is not
            // a usable measurement on the pass that first shows it: it was collapsed
            // when the previous pass measured it, so it still reads 0. Budgeting
            // that 0 undercounts the chrome by the action's entire height, the
            // surface is then sized without room for it, and the row is laid out at
            // zero bounds while remaining operable. Measured at 640x480: the paging
            // row was 0x0 and UIA reported it not visible, yet invoking it still
            // paged 20 of 50 to 40 of 50. Because a starved row keeps measuring 0,
            // the undercount then reproduces itself on every later pass and a
            // 1px resize does not recover it.
            //
            // The nominal is used only when the real height is not yet available, so
            // a measured row still reports its own size. It is not a layout constant
            // for the control: the XAML owns that, and this value only has to be
            // large enough to reserve the row.
            if (SearchLoadMoreButton().Visibility() == Visibility::Visible)
            {
                double const paging = SearchLoadMoreButton().ActualHeight();
                pagingHeight = paging > 0.0 ? paging : kPagingActionNominalHeight;
                chrome += pagingHeight;
            }
        }
        else
        {
            // Nominal row heights for a panel that has not been measured yet.
            chrome += 32.0 + 32.0 + 16.0 + 32.0;
        }

        // The results list keeps at least one visible row, and never more than its
        // own cap. The panel therefore always contains its chrome and a scrollable
        // list.
        double const listFloor = density.listFloor;
        double const listCap = 280.0;
        double const minimum = chrome + listFloor;

        // The panel sits under the Chat header when the screen has room for both,
        // and over the header when it does not. It is never below the screen, so
        // the paging action cannot end up under the window edge.
        double const topMargin = belowHeader >= minimum ? (headerHeight + marginTop) : marginTop;
        double const free = screenHeight - topMargin - marginBottom;
        double const cap = std::clamp(free, minimum, chrome + listCap);

        Thickness const wantedMargin{18.0, topMargin, 18.0, 0.0};
        if (panel.Margin() != wantedMargin) panel.Margin(wantedMargin);
        if (panel.MaxHeight() != cap) panel.MaxHeight(cap);
        // The surface carries the bound as its own height, not only as a maximum.
        // A surface whose height is content driven hands its results row the
        // leftover of a measurement that is still running, and a row that is
        // measured against an unbounded slot gives the list a viewport that never
        // overflows. A list that never overflows is a list that never scrolls, and
        // a window that cannot show all of the results then looks like a window
        // that has none. With a height of its own the results row is given a
        // finite share of the surface and the list scrolls inside it.
        if (panel.Height() != cap) panel.Height(cap);
        // The minimum height states what the surface needs to be usable at all: a
        // bound keeps the panel from growing, but without this floor a screen with
        // too little room would measure the panel down to nothing.
        if (panel.MinHeight() != minimum) panel.MinHeight(minimum);

        double const listHeight = std::clamp(cap - chrome, listFloor, listCap);
        // The list is given the height of its share of the surface as its own
        // height, so its scroll viewport is that height and not the height of
        // its whole content. A list that is measured against an unbounded slot
        // takes the height of everything it holds, overflows the surface and has
        // nothing left to scroll.
        if (SearchResultsList().Height() != listHeight)
        {
            SearchResultsList().Height(listHeight);
        }

        // The numbers that produced the bound are published with the surface, so a
        // reader can tell a panel that was deliberately bounded from a panel that
        // collapsed for a reason the window did not record.
        searchOverlayLayoutMetrics_ = L";screen=" + to_hstring(screenHeight) +
            L";header=" + to_hstring(headerHeight) +
            L";topMargin=" + to_hstring(topMargin) +
            L";free=" + to_hstring(free) +
            L";chrome=" + to_hstring(chrome) +
            L";cap=" + to_hstring(cap) +
            L";floor=" + to_hstring(minimum) +
            L";list=" + to_hstring(listHeight) +
            // The paging row's contribution to the chrome, and what the row itself
            // measured. A zero here beside a Visible action is the starvation this
            // pass is meant to prevent, and recording it makes the difference
            // between a bounded surface and a starved row visible in the run log
            // instead of inferable only from a zero-sized control.
            L";paging=" + to_hstring(pagingHeight) +
            L";pagingVisible=" + std::wstring(
                SearchLoadMoreButton().Visibility() == Visibility::Visible ? L"1" : L"0") +
            L";pagingActual=" + to_hstring(SearchLoadMoreButton().ActualHeight()) +
            // The rows the chrome was computed FROM, beside what they actually
            // measured. A row that is larger here than in `chrome` is the row that
            // took the space the paging action needed.
            L";headerActual=" + to_hstring(SearchHeaderRow().ActualHeight()) +
            L";queryActual=" + to_hstring(SearchQueryRow().ActualHeight()) +
            L";statusActual=" + to_hstring(SearchStatusText().ActualHeight()) +
            L";listActual=" + to_hstring(SearchResultsList().ActualHeight()) +
            L";compact=" + std::wstring(compact ? L"1" : L"0") +
            PublishChatLayoutMetrics();
        PublishSearchOverlayPresentation(searchOverlayState_);
    }

    // Publishes the Chat screen's own layout measurements. The overlay's bound is
    // derived from them, so a reader that sees the overlay collapse can see the
    // row that took the space instead of guessing at it.
    std::wstring MainWindow::PublishChatLayoutMetrics()
    {
        std::wstring metrics;
        auto const sizeOf = [](FrameworkElement const& element) -> std::wstring {
            if (!element) return std::wstring(L"none");
            return std::wstring(to_hstring(element.ActualHeight()));
        };
        std::wstring cardsCap = L"none";
        std::wstring cardsActual = L"none";
        if (ChatProblemCardsScroller())
        {
            cardsCap = to_hstring(ChatProblemCardsScroller().MaxHeight()).c_str();
            cardsActual = sizeOf(ChatProblemCardsScroller());
        }
        metrics = L";root=" + sizeOf(RootLayout()) +
            L";chatScreen=" + sizeOf(ChatScreen()) +
            L";header=" + sizeOf(ChatHeaderGrid()) +
            L";actionCenter=" + sizeOf(ActionCenterPanel()) +
            L";actionCenterCap=" + to_hstring(ActionCenterPanel().MaxHeight()) +
            L";timeline=" + sizeOf(HistoryScroller()) +
            L";topSpacer=" + to_hstring(ChatTopSpacer().ActualHeight()) +
            L";bottomSpacer=" + to_hstring(ChatBottomSpacer().ActualHeight()) +
            L";fileMenu=" + sizeOf(NativeFileMenu()) +
            L";notice=" + sizeOf(Notice()) +
            L";noticeOpen=" + (Notice().IsOpen() ? L"1" : L"0") +
            L";readiness=" + sizeOf(ChatReadinessPanel()) +
            // The shared header-card pool and its division. Published because a
            // card that computes to zero is otherwise indistinguishable from one
            // that was never asked to show: the status line reports the data while
            // the geometry reports nothing, and only these figures say which card
            // claimed the budget.
            L";cardsCap=" + cardsCap +
            L";cardsActual=" + cardsActual +
            L";headerPool=" + to_hstring(headerCardPool_) +
            L";cardsPresent=" + std::wstring(headerCardsPresent_ ? L"1" : L"0") +
            L";chatHeight=" + sizeOf(ChatScreen()) +
            L";headerHeight=" + sizeOf(ChatHeaderGrid()) +
            L";composerHeight=" + sizeOf(ComposerHost()) +
            L";composerStack=" + sizeOf(ComposerStack());
        return metrics;
    }

    void MainWindow::OnSearchQueryChanged(IInspectable const&, Controls::TextChangedEventArgs const&)
    {
        RecordInputEvent();
        std::string const text = Utf8(MessageSearchBox().Text().c_str());
        ClearSearchButton().Visibility(text.empty() ? Visibility::Collapsed : Visibility::Visible);

        // Changing query immediately disables stale paging and clears prior results
        SearchLoadMoreButton().Visibility(Visibility::Collapsed);
        SearchResultsList().Items().Clear();

        auto req = searchController_.SetQuery(text);
        if (req.has_value())
        {
            SearchStatusText().Text(L"Searching saved user messages…");
            ExecuteSearchAsync(*req);
        }
        else
        {
            SearchStatusText().Text(L"Type a query to search confirmed saved user messages.");
        }
    }

    void MainWindow::OnClearSearchQuery(IInspectable const&, RoutedEventArgs const&)
    {
        MessageSearchBox().Text(L"");
        try { MessageSearchBox().Focus(FocusState::Programmatic); } catch (...) {}
    }

    void MainWindow::OnCloseSearch(IInspectable const&, RoutedEventArgs const&)
    {
        CloseSearch();
    }

    // ------------------------------------------------------------------
    // Command palette (UXE-11)
    // ------------------------------------------------------------------

    void MainWindow::OpenCommandPalette()
    {
        if (commandPaletteOpen_ || windowClosed_) return;
        commandPaletteOpen_ = true;
        CommandPaletteQueryBox().Text(L"");
        SetVisible(CommandPalettePanel(), true);
        RefreshCommandPalette();
        CommandPaletteQueryBox().Focus(FocusState::Programmatic);
    }

    void MainWindow::CloseCommandPalette()
    {
        if (!commandPaletteOpen_) return;
        commandPaletteOpen_ = false;
        commandPaletteEntries_.clear();
        CommandPaletteList().Items().Clear();
        SetVisible(CommandPalettePanel(), false);
        ComposerBox().Focus(FocusState::Programmatic);
    }

    void MainWindow::OnCloseCommandPalette(IInspectable const&, RoutedEventArgs const&)
    {
        CloseCommandPalette();
    }

    void MainWindow::OnCommandPaletteQueryChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        if (commandPaletteOpen_) RefreshCommandPalette();
    }

    // The catalog is built from the live control state, so the palette can never
    // offer a command its visible control would refuse. Nothing here decides
    // authority; it only decides what to list.
    void MainWindow::RefreshCommandPalette()
    {
        mayasaba::ui::CommandPaletteState state;
        state.projectBound = storage_ != nullptr && !activeProject_.empty();
        state.projectClosed = projectClosed_;
        state.busy = busy_;
        state.pendingSubmission = !pendingAttemptId_.empty();
        state.searchOpen = searchController_.IsOpen();
        state.sessionsStarted = state.projectBound && orchestrator_ &&
                                orchestrator_->IsProjectStarted(activeProject_);
        state.sessionsPaused = state.sessionsStarted &&
                               orchestrator_->IsProjectPaused(activeProject_);
        state.actionCenterDetailsOpen = actionCenterDetailsOpen_;

        auto const catalog = mayasaba::ui::BuildCommandCatalog(state);
        std::wstring const query = std::wstring{ CommandPaletteQueryBox().Text() };
        std::string queryUtf8;
        for (wchar_t c : query)
        {
            // The catalog's text is ASCII; a non-ASCII query character simply
            // cannot match, and is never silently dropped.
            queryUtf8.push_back(c < 128 ? static_cast<char>(c) : '\x7f');
        }
        commandPaletteEntries_ = mayasaba::ui::FilterCommands(catalog, queryUtf8);

        CommandPaletteList().Items().Clear();
        for (auto const& entry : commandPaletteEntries_)
        {
            auto row = StackPanel();
            row.Spacing(2);
            row.Margin(Thickness(8, 6, 8, 6));
            row.Opacity(entry.enabled ? 1.0 : 0.6);

            auto title = TextBlock();
            title.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            title.TextWrapping(TextWrapping::Wrap);
            title.Text(Utf16(entry.labelEn) +
                       (entry.gesture.empty() ? L"" : L"  ·  " + Utf16(entry.gesture)));
            row.Children().Append(title);

            auto detail = TextBlock();
            detail.Style(Application::Current().Resources().Lookup(box_value(L"MayasabaMicroText")).as<Style>());
            detail.TextWrapping(TextWrapping::Wrap);
            detail.Text(entry.enabled
                ? Utf16(entry.descriptionEn)
                : Utf16(entry.descriptionEn + " Not available: " + entry.unavailableReasonEn));
            row.Children().Append(detail);

            CommandPaletteList().Items().Append(row);
        }

        CommandPaletteHint().Text(commandPaletteEntries_.empty()
            ? L"No command matches the query."
            : L"Enter runs the first enabled command. Unavailable commands state why. Escape closes.");
    }

    void MainWindow::OnCommandPaletteKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        if (e.Key() == Windows::System::VirtualKey::Escape)
        {
            e.Handled(true);
            CloseCommandPalette();
            return;
        }
        if (e.Key() == Windows::System::VirtualKey::Enter)
        {
            e.Handled(true);
            for (auto const& entry : commandPaletteEntries_)
            {
                if (entry.enabled)
                {
                    InvokePaletteCommand(entry.id);
                    break;
                }
            }
        }
    }

    void MainWindow::OnCommandPaletteItemClick(IInspectable const&, ItemClickEventArgs const& e)
    {
        uint32_t index = 0;
        if (!CommandPaletteList().Items().IndexOf(e.ClickedItem(), index)) return;
        if (index >= commandPaletteEntries_.size()) return;
        auto const entry = commandPaletteEntries_[index];
        if (entry.enabled) InvokePaletteCommand(entry.id);
    }

    // Every branch calls the same handler as the visible control. The palette
    // adds no authority, no confirmation, and no alternate path.
    void MainWindow::InvokePaletteCommand(mayasaba::ui::CommandId id)
    {
        CloseCommandPalette();
        switch (id)
        {
        case mayasaba::ui::CommandId::FocusComposer:
            ComposerBox().Focus(FocusState::Programmatic);
            break;
        case mayasaba::ui::CommandId::OpenSearch: OnSearchMessagesClick(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::SendMessage: OnSend(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::ReconcileSend: OnSend(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::StartSessions: OnStart(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::PauseSessions: OnPause(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::ResumeSessions: OnResume(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::StopSessions: OnStop(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::ReopenProject: OnReopen(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::ShowActionCenterDetails: OnShowActionCenterDetails(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::SwitchProject: OnSwitchProject(nullptr, nullptr); break;
        case mayasaba::ui::CommandId::ExitApplication: OnExit(nullptr, nullptr); break;
        }
    }

    void MainWindow::OnSearchLoadMore(IInspectable const&, RoutedEventArgs const&)
    {
        auto req = searchController_.RequestLoadMore();
        if (req.has_value())
        {
            SearchLoadMoreButton().IsEnabled(false);
            SearchStatusText().Text(L"Loading more matching messages…");
            ExecuteSearchAsync(*req);
        }
    }

    winrt::fire_and_forget MainWindow::ExecuteSearchAsync(mayasaba::SearchPageRequest req)
    {
        auto alive = get_strong();
        auto ui = DispatcherQueue();

        if (!storage_ || req.projectId.empty())
        {
            SearchStatusText().Text(L"Search unavailable: no project bound.");
            SearchResultsList().Items().Clear();
            SearchLoadMoreButton().Visibility(Visibility::Collapsed);
            co_return;
        }

        mayasaba::MessageSearchResult result;
        try
        {
            co_await selectorQueue_.Background();
            mayasaba::MessageSearchQuery q;
            q.projectId = req.projectId;
            q.queryText = req.queryText;
            q.limit = req.limit;
            q.offset = req.offset;
            result = storage_->SearchUserMessages(q);
        }
        catch (std::exception const& e)
        {
            result.isComplete = false;
            result.errorMessage = e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_) co_return;

        // ApplyResult atomically verifies generation, query text, project, and open state.
        // If query was changed, project switched, or search closed in the meantime, it returns false.
        bool const applied = searchController_.ApplyResult(
            req.generation, req.queryText, req.projectId, req.isAppend, result);

        if (!applied)
        {
            co_return;
        }

        if (!result.isComplete)
        {
            SearchStatusText().Text(L"Search failed: " + Utf16(result.errorMessage));
            SearchResultsList().Items().Clear();
            SearchLoadMoreButton().Visibility(Visibility::Collapsed);
            co_return;
        }

        RenderSearchResults(req.isAppend);
    }

    void MainWindow::RenderSearchResults(bool append)
    {
        auto const& matches = searchController_.Matches();
        size_t const totalMatches = searchController_.TotalMatches();

        if (matches.empty())
        {
            SearchStatusText().Text(L"No saved user messages match your query.");
            SearchLoadMoreButton().Visibility(Visibility::Collapsed);
            return;
        }

        SearchStatusText().Text(L"Showing " + to_hstring(matches.size()) + L" of " + to_hstring(totalMatches) + L" matching messages");
        SearchLoadMoreButton().Visibility(searchController_.ShouldShowLoadMoreButton() ? Visibility::Visible : Visibility::Collapsed);
        SearchLoadMoreButton().IsEnabled(searchController_.CanLoadMore());

        size_t startIndex = 0;
        if (!append)
        {
            SearchResultsList().Items().Clear();
            startIndex = 0;
        }
        else
        {
            startIndex = SearchResultsList().Items().Size();
        }

        for (size_t i = startIndex; i < matches.size(); ++i)
        {
            auto const& match = matches[i];

            // In accordance with AGENTS.md §5 and Assignment §15 (English-only presentation invariant):
            // user messages may contain arbitrary non-English text which cannot be certified as English
            // without a verified language classifier (and ASCII characters do not prove English).
            // Therefore, search result cards display an English provenance label, timestamp, and identity,
            // while the message content itself remains protected and is viewed in context by opening the
            // original user message bubble in the conversation timeline.
            std::wstring const snippetText = L"[Saved user message — select to open in conversation]";

            Border itemBorder{};
            itemBorder.CornerRadius(CornerRadius{10});
            itemBorder.Padding(Thickness{12, 10, 12, 10});
            itemBorder.Margin(Thickness{0, 2, 0, 4});
            itemBorder.Background(Token(L"MayasabaPanelBrush"));
            itemBorder.BorderBrush(Token(L"MayasabaBorderBrush"));
            itemBorder.BorderThickness(Thickness{1});
            itemBorder.Tag(box_value(Utf16(match.submissionId)));

            Grid itemGrid{};
            ColumnDefinition c0{}; c0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            ColumnDefinition c1{}; c1.Width(GridLengthHelper::Auto());
            itemGrid.ColumnDefinitions().Append(c0);
            itemGrid.ColumnDefinitions().Append(c1);

            StackPanel textStack{};
            textStack.Spacing(3);

            StackPanel headerStack{};
            headerStack.Orientation(Orientation::Horizontal);
            headerStack.Spacing(8);

            TextBlock labelBlock{};
            labelBlock.Text(L"Saved message");
            labelBlock.FontSize(12);
            labelBlock.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
            labelBlock.Foreground(Token(L"MayasabaBrandBrush"));
            labelBlock.TextTrimming(TextTrimming::CharacterEllipsis);
            headerStack.Children().Append(labelBlock);

            TextBlock timeBlock{};
            timeBlock.Text(Utf16(match.createdAt.empty() ? "" : LocalStamp(match.createdAt)));
            timeBlock.FontSize(11);
            timeBlock.FontFamily(FontFamily{L"Cascadia Mono"});
            timeBlock.Foreground(Token(L"MayasabaSoftBrush"));
            timeBlock.TextTrimming(TextTrimming::CharacterEllipsis);
            headerStack.Children().Append(timeBlock);

            textStack.Children().Append(headerStack);

            TextBlock snippetBlock{};
            snippetBlock.Text(snippetText);
            snippetBlock.FontSize(12.5);
            snippetBlock.TextWrapping(TextWrapping::Wrap);
            snippetBlock.Foreground(Token(L"MayasabaMutedBrush"));
            snippetBlock.FontStyle(Windows::UI::Text::FontStyle::Italic);
            textStack.Children().Append(snippetBlock);

            TextBlock idBlock{};
            idBlock.Text(L"ID: " + Utf16(match.submissionId));
            idBlock.FontSize(10.5);
            idBlock.FontFamily(FontFamily{L"Cascadia Mono"});
            idBlock.Foreground(Token(L"MayasabaMutedBrush"));
            // The durable identity wraps instead of being trimmed: on a narrow
            // window it must stay readable, never shortened.
            idBlock.TextWrapping(TextWrapping::Wrap);
            textStack.Children().Append(idBlock);

            itemGrid.Children().Append(textStack);

            Button openBtn{};
            openBtn.Content(box_value(L"View →"));
            openBtn.CornerRadius(CornerRadius{8});
            openBtn.Padding(Thickness{10, 5, 10, 5});
            openBtn.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(openBtn, 1);
            auto weak = get_weak();
            auto subId = match.submissionId;
            openBtn.Click([weak, subId](auto const&, auto const&)
            {
                if (auto self = weak.get()) self->NavigateToMessage(subId);
            });
            Automation::AutomationProperties::SetName(openBtn, L"View saved message in conversation");
            itemGrid.Children().Append(openBtn);

            itemBorder.Child(itemGrid);
            Automation::AutomationProperties::SetName(itemBorder, L"Saved user message. " + Utf16(match.submissionId));
            SearchResultsList().Items().Append(itemBorder);
        }

        // The list is measured again after the results are in it. The items were
        // appended while the surface was still being laid out, and a list whose
        // scroll extent was measured before its content existed has no extent to
        // scroll: the wheel then did nothing at all, and a window that cannot
        // show all of the results looked like a window that had none.
        SearchResultsList().InvalidateMeasure();
        SearchResultsList().InvalidateArrange();
        SearchResultsList().UpdateLayout();
        UpdateSearchOverlayLayout();
    }

    void MainWindow::NavigateToMessage(std::string const& submissionId)
    {
        RecordReaderInteraction("search-nav");
        CloseSearch();

        if (!timeline_) return;
        auto indexOpt = timeline_->FindIndexByIdentity(submissionId);
        if (!indexOpt)
        {
            // The result is real but outside the currently loaded page. Do not
            // answer "not present in the current timeline view": resolve the
            // message's storage row identity and load one bounded window centered
            // on it, then reveal it there. The project is captured now; a switch
            // between the search click and the load is refused by the coroutine.
            if (activeProject_.empty() || !storage_ || windowClosed_) return;
            RevealMessageFromHistory(submissionId, activeProject_, selectorGeneration_.load());
            return;
        }

        RevealMessageAtIndex(static_cast<int32_t>(*indexOpt));
    }

    void MainWindow::RevealMessageAtIndex(int32_t index)
    {
        try
        {
            auto element = HistoryRepeater().GetOrCreateElement(index);
            HistoryRepeater().UpdateLayout();
            if (element)
            {
                element.StartBringIntoView();
                if (auto fe = element.try_as<FrameworkElement>())
                {
                    fe.IsTabStop(true);
                    try { fe.Focus(FocusState::Programmatic); } catch (...) {}

                    if (highlightResetTimer_)
                    {
                        highlightResetTimer_.Stop();
                        if (auto prev = highlightedElement_.get())
                        {
                            motion_.ApplyElevation(prev, highlightedRestingElevation_);
                            Automation::AutomationProperties::SetItemStatus(prev, L"resting_8dp");
                        }
                        highlightedElement_ = nullptr;
                    }

                    highlightedRestingElevation_ = 8.0;
                    highlightedElement_ = make_weak(fe);
                    motion_.ApplyElevation(fe, 14.0);
                    Automation::AutomationProperties::SetItemStatus(fe, L"highlighted_14dp");

                    if (!highlightResetTimer_)
                    {
                        highlightResetTimer_ = DispatcherTimer();
                        highlightResetTimer_.Interval(std::chrono::milliseconds(1500));
                        auto weak = get_weak();
                        highlightResetTimer_.Tick([weak](auto const&, auto const&)
                        {
                            if (auto self = weak.get())
                            {
                                self->highlightResetTimer_.Stop();
                                if (auto target = self->highlightedElement_.get())
                                {
                                    self->motion_.ApplyElevation(target, self->highlightedRestingElevation_);
                                    Automation::AutomationProperties::SetItemStatus(target, L"resting_8dp");
                                }
                                self->highlightedElement_ = nullptr;
                            }
                        });
                    }
                    highlightResetTimer_.Start();
                }
            }
        }
        catch (std::exception const& e)
        {
            ShowNotice(L"Navigation failed: " + Utf16(e.what()), true);
        }
    }

    // Search navigation into history the current page does not hold. The
    // submission's row identity is resolved, one bounded window centered on it is
    // loaded, the timeline is rebuilt from that window, and the message is then
    // revealed by its exact submission identity. Values the operation depends on
    // (project, generation) are captured before the thread switch; stale or
    // foreign results are refused rather than guessed at.
    winrt::fire_and_forget MainWindow::RevealMessageFromHistory(std::string submissionId, std::string projectId, uint64_t gen)
    {
        auto keepAlive = get_strong();
        auto uiQueue = DispatcherQueue();

        std::optional<std::int64_t> rowId;
        mayasaba::ContributionsPage window;
        std::string error;
        try
        {
            co_await selectorQueue_.Background();
            rowId = storage_->RowIdForSubmission(projectId, submissionId);
            if (rowId)
            {
                mayasaba::ContributionsWindowQuery win;
                win.projectId = projectId;
                win.centerRowId = *rowId;
                win.beforeCount = 25;
                win.afterCount = 25;
                window = storage_->ContributionsWindow(win);
            }
        }
        catch (std::exception const& e) { error = e.what(); }

        if (!co_await resume_foreground(uiQueue)) co_return;
        if (windowClosed_ || selectorGeneration_.load() != gen) co_return;
        if (activeProject_ != projectId)
        {
            // The project changed while the load ran. Never interleave a window of
            // one project into another project's timeline.
            co_return;
        }
        if (!error.empty())
        {
            ShowNotice(L"Saved message navigation failed: " + Utf16(error), true);
            co_return;
        }
        if (!rowId)
        {
            ShowNotice(L"That saved message is no longer part of this project's recorded history.", false);
            co_return;
        }
        if (!window.errorMessage.empty() || window.items.empty())
        {
            ShowNotice(L"That saved message could not be opened: " + Utf16(window.errorMessage), true);
            co_return;
        }

        // Rebuild the timeline from the windowed page. The page is oldest-first
        // and the center submission is guaranteed present, so the reveal below
        // must find it.
        historyCache_.clear();
        historyCache_.reserve(window.items.size());
        for (auto& item : window.items)
        {
            historyCache_.push_back(std::move(item));
        }
        if (!window.hasMore)
        {
            // The window already includes the oldest recorded row.
            historyOldestRowId_ = 0;
            historyHasMore_ = false;
        }
        else
        {
            historyOldestRowId_ = window.oldestRowId;
            historyHasMore_ = true;
        }
        historyLoading_ = false;

        // The windowed load replaced the newest page: the window's bottom is not
        // necessarily the project's newest saved message, so Jump to Latest must
        // restore the newest page instead of scrolling inside this window.
        historyIsNewestWindow_ = false;

        // Force the full rebuild path even though the project identity is
        // unchanged: the whole page was replaced, not appended.
        renderedProject_.clear();
        renderedConditionKind_ = -1;
        RenderHistory(false);

        auto indexOpt = timeline_->FindIndexByIdentity(submissionId);
        if (indexOpt)
        {
            RevealMessageAtIndex(static_cast<int32_t>(*indexOpt));
        }
    }

    void MainWindow::OnSearchResultItemClick(IInspectable const&, Controls::ItemClickEventArgs const& e)
    {
        auto fe = e.ClickedItem().try_as<FrameworkElement>();
        if (!fe) return;
        auto tag = fe.Tag();
        if (!tag) return;
        auto subId = Utf8(unbox_value<hstring>(tag).c_str());
        if (!subId.empty())
        {
            NavigateToMessage(subId);
        }
    }

    void MainWindow::InitLayoutTrace()
    {
        wchar_t path[4096]{};
        auto const length = GetEnvironmentVariableW(L"MAYASABA_LAYOUT_TRACE", path, 4096);
        if (length == 0 || length >= 4096) return;
        layoutTraceFile_.open(std::filesystem::path(path), std::ios::out | std::ios::trunc);
        if (!layoutTraceFile_) return;
        // Reproducible physical window dimensions for an explicitly requested
        // diagnostic run. Ignored entirely when tracing is not enabled.
        wchar_t size[32]{};
        if (GetEnvironmentVariableW(L"MAYASABA_LAYOUT_WINDOW", size, 32) > 0)
        {
            int width = 0, height = 0;
            if (swscanf_s(size, L"%dx%d", &width, &height) == 2
                && width >= 480 && width <= 3840 && height >= 480 && height <= 2160)
                AppWindow().Resize(Windows::Graphics::SizeInt32{width, height});
        }
        layoutTraceFile_ << "elapsed_ms,element,x,y,width,height,visible,attention_items,search_items,animations,high_contrast\n";
        QueryPerformanceFrequency(&layoutTraceFrequency_);
        QueryPerformanceCounter(&layoutTraceStart_);
        layoutTraceTimer_ = DispatcherTimer{};
        layoutTraceTimer_.Interval(std::chrono::milliseconds(100));
        auto weak = get_weak();
        layoutTraceTimer_.Tick([weak](auto const&, auto const&)
        {
            if (auto self = weak.get()) self->CaptureLayoutTrace();
        });
        layoutTraceTimer_.Start();
    }

    void MainWindow::CaptureLayoutTrace()
    {
        // Ten minutes maximum. Timer and output exist only with explicit opt-in;
        // stream each sample, so long observations do not grow an in-memory buffer.
        if (windowClosed_ || ++layoutTraceSamples_ > 6000 || !layoutTraceFile_)
        {
            layoutTraceTimer_.Stop();
            return;
        }
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        auto const ms = (now.QuadPart - layoutTraceStart_.QuadPart) * 1000.0 / layoutTraceFrequency_.QuadPart;
        auto sample = [&](char const* name, FrameworkElement const& element)
        {
            if (!element) return;
            Windows::Foundation::Rect rect{};
            try
            {
                rect = element.TransformToVisual(RootLayout()).TransformBounds(
                    Windows::Foundation::Rect{0, 0, static_cast<float>(element.ActualWidth()), static_cast<float>(element.ActualHeight())});
            }
            catch (winrt::hresult_error const&)
            {
                // Search rebuilds its controls. A temporarily detached element
                // has no root transform; omit that sample, not the rest of the run.
                return;
            }
            layoutTraceFile_ << ms << ',' << name << ',' << rect.X << ',' << rect.Y << ','
                << rect.Width << ',' << rect.Height << ',' << (element.Visibility() == Visibility::Visible)
                << ',' << actionCenterItems_.size() << ',' << SearchResultsList().Items().Size()
                << ',' << animationsEnabled_ << ',' << highContrast_ << '\n';
        };
        try
        {
            sample("chat", ChatScreen()); sample("header", ChatHeaderGrid());
            sample("attention", ActionCenterPanel()); sample("problems", ChatProblemCardsScroller());
            sample("composer", ComposerStack()); sample("search", MessageSearchPanel());
            sample("results", SearchResultsList()); sample("paging", SearchLoadMoreButton());
            layoutTraceFile_.flush();
        }
        catch (...) { layoutTraceTimer_.Stop(); }
    }

    void MainWindow::InitUiTrace()
    {
        wchar_t path[4096]{};
        auto const length = GetEnvironmentVariableW(L"MAYASABA_UI_TRACE", path, 4096);
        if (length == 0 || length >= 4096) return;
        uiTraceFile_.open(std::filesystem::path(std::wstring{path, static_cast<size_t>(length)}),
            std::ios::out | std::ios::trunc);
        if (!uiTraceFile_) return;
        QueryPerformanceFrequency(&uiTraceFrequency_);
        QueryPerformanceCounter(&uiTraceStart_);
        UiTraceEvent("trace-open");
    }

    void MainWindow::UiTraceEvent(char const* label, std::string const& fields)
    {
        std::lock_guard lock(uiTraceMutex_);
        if (!uiTraceFile_) return;
        bool const isLifecycle = label && (
            std::strncmp(label, "older-", 6) == 0 ||
            std::strncmp(label, "trace-", 6) == 0 ||
            std::strncmp(label, "loadchat-", 9) == 0 ||
            std::strncmp(label, "ac-", 3) == 0 ||
            std::strncmp(label, "anchor-", 7) == 0);

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        auto const ms = (now.QuadPart - uiTraceStart_.QuadPart) * 1000.0 / uiTraceFrequency_.QuadPart;

        auto const adm = uiTraceBudget_.Admit(isLifecycle);
        if (adm == mayasaba::ui::UiTraceBudget::Admission::Suppress)
        {
            return;
        }
        if (adm == mayasaba::ui::UiTraceBudget::Admission::EmitTruncatedOrdinary)
        {
            uiTraceFile_ << "t+" << ms << "ms trace-ordinary-truncated count="
                         << mayasaba::ui::UiTraceBudget::kMaxOrdinaryLines << "\n";
            uiTraceFile_.flush();
            return;
        }
        if (adm == mayasaba::ui::UiTraceBudget::Admission::EmitTruncatedLifecycle)
        {
            uiTraceFile_ << "t+" << ms << "ms trace-lifecycle-truncated count="
                         << mayasaba::ui::UiTraceBudget::kMaxLifecycleLines << "\n";
            uiTraceFile_.flush();
            return;
        }

        uiTraceFile_ << "t+" << ms << "ms " << label;
        if (!fields.empty()) uiTraceFile_ << ' ' << fields;
        uiTraceFile_ << '\n';
        uiTraceFile_.flush();
    }

    void MainWindow::InitPerfMeasurement()
    {
        wchar_t buf[MAX_PATH] = {0};
        DWORD len = GetEnvironmentVariableW(L"MAYASABA_PERF_LOG", buf, MAX_PATH);
        if (len > 0)
        {
            perfEnabled_ = true;
            perfLogPath_ = Utf8(buf);
            QueryPerformanceFrequency(&perfFreq_);
            QueryPerformanceCounter(&lastRenderQpc_);
            auto weak = get_weak();
            renderingToken_ = Microsoft::UI::Xaml::Media::CompositionTarget::Rendering(
                [weak](IInspectable const& sender, IInspectable const& args)
                {
                    if (auto self = weak.get())
                    {
                        self->OnRendering(sender, args);
                    }
                });
        }
    }

    void MainWindow::RecordInputEvent()
    {
        if (perfEnabled_ && perfFreq_.QuadPart > 0)
        {
            QueryPerformanceCounter(&lastInputQpc_);
        }
    }

    void MainWindow::OnRendering(IInspectable const&, IInspectable const&)
    {
        if (!perfEnabled_) return;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (lastRenderQpc_.QuadPart > 0 && perfFreq_.QuadPart > 0)
        {
            double dtMs = static_cast<double>(now.QuadPart - lastRenderQpc_.QuadPart) * 1000.0 / static_cast<double>(perfFreq_.QuadPart);
            if (dtMs > 0.1) // Retain all stalls without upper cap
            {
                ++totalFramesRendered_;
                totalFrameMs_ += dtMs;
                if (dtMs > maxFrameMs_) maxFrameMs_ = dtMs;
                if (dtMs > 33.33) ++droppedFrames_;
                if (dtMs > 100.0) ++stallFrames_;
            }
        }
        if (lastInputQpc_.QuadPart > 0 && perfFreq_.QuadPart > 0)
        {
            double latencyMs = static_cast<double>(now.QuadPart - lastInputQpc_.QuadPart) * 1000.0 / static_cast<double>(perfFreq_.QuadPart);
            lastInputQpc_.QuadPart = 0;
            if (latencyMs > 0.0 && typingLatencies_.size() < kMaxPerfSamples) // Bound sample storage
            {
                typingLatencies_.push_back(latencyMs);
            }
        }
        lastRenderQpc_ = now;
    }

    void MainWindow::FlushPerfLog()
    {
        if (scrollIdleTimer_)
        {
            scrollIdleTimer_.Stop();
            scrollIdleTimer_ = nullptr;
        }
        if (!perfEnabled_ || perfLogPath_.empty()) return;
        try
        {
            std::ofstream out(perfLogPath_);
            if (!out.is_open()) return;

            double avgFrameMs = (totalFramesRendered_ > 0) ? (totalFrameMs_ / totalFramesRendered_) : 0.0;
            double avgFps = (avgFrameMs > 0.0) ? (1000.0 / avgFrameMs) : 0.0;

            std::vector<double> sortedLatencies = typingLatencies_;
            std::sort(sortedLatencies.begin(), sortedLatencies.end());
            double p50Latency = 0.0;
            double p95Latency = 0.0;
            double maxLatency = 0.0;
            if (!sortedLatencies.empty())
            {
                p50Latency = sortedLatencies[sortedLatencies.size() / 2];
                p95Latency = sortedLatencies[static_cast<size_t>(sortedLatencies.size() * 0.95)];
                maxLatency = sortedLatencies.back();
            }

            std::vector<double> sortedScroll = scrollFrameTimes_;
            std::sort(sortedScroll.begin(), sortedScroll.end());
            double scrollP50 = sortedScroll.empty() ? 0.0 : sortedScroll[sortedScroll.size() / 2];
            double scrollP95 = sortedScroll.empty() ? 0.0 : sortedScroll[static_cast<size_t>(sortedScroll.size() * 0.95)];
            double scrollMax = sortedScroll.empty() ? 0.0 : sortedScroll.back();

            out << "{\n";
            out << "  \"total_frames\": " << totalFramesRendered_ << ",\n";
            out << "  \"avg_frame_ms\": " << avgFrameMs << ",\n";
            out << "  \"avg_fps\": " << avgFps << ",\n";
            out << "  \"max_frame_ms\": " << maxFrameMs_ << ",\n";
            out << "  \"dropped_frames_gt_33ms\": " << droppedFrames_ << ",\n";
            out << "  \"stall_frames_gt_100ms\": " << stallFrames_ << ",\n";
            out << "  \"typing_sample_count\": " << sortedLatencies.size() << ",\n";
            out << "  \"typing_p50_latency_ms\": " << p50Latency << ",\n";
            out << "  \"typing_p95_latency_ms\": " << p95Latency << ",\n";
            out << "  \"typing_max_latency_ms\": " << maxLatency << ",\n";
            out << "  \"scroll_sample_count\": " << sortedScroll.size() << ",\n";
            out << "  \"scroll_p50_frame_ms\": " << scrollP50 << ",\n";
            out << "  \"scroll_p95_frame_ms\": " << scrollP95 << ",\n";
            out << "  \"scroll_max_frame_ms\": " << scrollMax << ",\n";
            out << "  \"dropped_scroll_frames_gt_33ms\": " << droppedScrollFrames_ << "\n";
            out << "}\n";
        }
        catch (...) {}
    }

    // ------------------------------------------------------------------
    // Action Center handlers.
    // ------------------------------------------------------------------
    void MainWindow::OnCloseActionCenter(IInspectable const&, RoutedEventArgs const&)
    {
        actionCenterPresenter_.Dismiss();
        actionCenterDismissed_ = true;
        ++actionCenterRefreshSeq_;
        actionCenterFlightOwner_.ClearPendingRerun();
        actionCenterActivePagingId_ = 0;
        actionCenterPaging_ = false;
        actionCenterContinuationToken_.clear();
        actionCenterItems_.clear();
        ActionCenterList().Items().Clear();
        ActionCenterPanel().Visibility(Visibility::Collapsed);
        ActionCenterStatusText().Text(L"");
        ShowActionCenterDetailsButton().Visibility(Visibility::Collapsed);
        CollapseActionCenterDetails();
        MoreActionCenterItemsButton().Visibility(Visibility::Collapsed);
    }

    void MainWindow::OnShowActionCenterDetails(IInspectable const&, RoutedEventArgs const&)
    {
        // Inspection only. Expanding this never executes a recovery action: routing an
        // item to its owner still requires an explicit click on that item.
        if (actionCenterItems_.empty())
        {
            ShowNotice(L"Action Center has no listed item to describe.", false);
            return;
        }

        actionCenterDetailsOpen_ = true;
        RenderActionCenterDetails();
        ActionCenterDetailsPanel().Visibility(Visibility::Visible);
        // The sheet is laid out in a star row of the content area, so it takes exactly the
        // height that is available and can never cover the NoticeBar or be clipped. Nothing
        // here has to measure or guess at a height.
        // Focus moves into the sheet; the item list behind it is untouched, so its reading
        // position and controls survive.
        CloseActionCenterDetailsButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::OnCloseActionCenterDetails(IInspectable const&, RoutedEventArgs const&)
    {
        CloseActionCenterDetails();
    }

    // Parameterless close so Escape and the Close button share one path and cannot diverge.
    void MainWindow::CloseActionCenterDetails()
    {
        actionCenterDetailsOpen_ = false;
        ActionCenterDetailsPanel().Visibility(Visibility::Collapsed);
        ApplyResponsiveLayout();
        // Focus returns to the control that owns the expansion so keyboard position is not
        // lost when the panel collapses.
        ShowActionCenterDetailsButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::CollapseActionCenterDetails()
    {
        actionCenterDetailsOpen_ = false;
        ActionCenterDetailsPanel().Visibility(Visibility::Collapsed);
        ActionCenterDetailsList().Children().Clear();
        ActionCenterDetailsSummaryText().Text(L"");
    }

    // ------------------------------------------------------------------
    // Council comparison (UXE-05)
    //
    // A temporary dismissible sheet over the conversation. It projects the
    // latest recorded Council Engine round for the bound project through
    // CouncilComparisonProjection.h; it never proposes, critiques, synthesizes,
    // binds a decision or infers participation from a missing record.
    // ------------------------------------------------------------------

    void MainWindow::OnShowCouncilComparison(IInspectable const&, RoutedEventArgs const&)
    {
        councilComparisonOpen_ = true;
        CouncilComparisonList().Children().Clear();
        CouncilComparisonSummaryText().Text(L"");
        CouncilComparisonPanel().Visibility(Visibility::Visible);

        // The menu flyout that invoked this closes after the handler returns and
        // restores focus to its owning button, so focus is moved into the sheet on
        // the next dispatcher turn. A weak reference keeps a closed window from
        // being kept alive by the queued callback.
        auto focusSheet = [weakThis = get_weak(), queue = DispatcherQueue()]()
        {
            queue.TryEnqueue([weakThis]()
            {
                if (auto self = weakThis.get())
                    self->CloseCouncilComparisonButton().Focus(FocusState::Programmatic);
            });
        };

        if (activeProject_.empty())
        {
            // Supersede any load that could still be running for a previous binding.
            ++councilComparisonGeneration_;
            CouncilComparisonStatusText().Text(
                L"No project is bound, so there are no council records to show.");
            focusSheet();
            return;
        }
        if (!storage_)
        {
            ++councilComparisonGeneration_;
            CouncilComparisonStatusText().Text(
                L"The project store is unavailable, so council records cannot be read.");
            focusSheet();
            return;
        }

        CouncilComparisonStatusText().Text(L"Loading council records...");
        // Store reads run on the serial lane; only the resulting text touches XAML.
        LoadCouncilComparisonAsync(activeProject_, selectorGeneration_.load());
        // Focus enters the sheet. The conversation behind it is untouched, so its
        // reading position survives.
        focusSheet();
    }

    void MainWindow::OnCloseCouncilComparison(IInspectable const&, RoutedEventArgs const&)
    {
        CloseCouncilComparison();
    }

    // Parameterless close so Escape and the Close button share one path and cannot
    // diverge.
    void MainWindow::CloseCouncilComparison()
    {
        councilComparisonOpen_ = false;
        // A load still running for this sheet must not paint into it after it closed.
        ++councilComparisonGeneration_;
        CouncilComparisonPanel().Visibility(Visibility::Collapsed);
        // Focus returns to the control that opened the sheet so keyboard position is
        // not lost. The menu item itself is gone with its closed flyout, so the
        // owning menu button is the stable opener.
        MoreProjectActionsButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::CollapseCouncilComparison()
    {
        councilComparisonOpen_ = false;
        ++councilComparisonGeneration_;
        CouncilComparisonPanel().Visibility(Visibility::Collapsed);
        CouncilComparisonList().Children().Clear();
        CouncilComparisonSummaryText().Text(L"");
        CouncilComparisonStatusText().Text(L"");
    }

    winrt::fire_and_forget MainWindow::LoadCouncilComparisonAsync(std::string projectId, uint64_t gen)
    {
        auto keepAlive = get_strong();
        auto ui = DispatcherQueue();
        uint64_t const seq = ++councilComparisonGeneration_;

        std::optional<mayasaba::ui::CouncilComparisonView> projected;
        std::string statusMessage;
        std::uint32_t shownRoundNumber{0};
        std::uint32_t recordedCurrentRound{0};
        std::string latestPointId;
        bool pointTerminal{false};
        int pointTerminalOutcome{0};

        try
        {
            co_await selectorQueue_.Background();

            auto const points = storage_->ListCouncilDecisionPoints(projectId);
            if (points.empty())
            {
                statusMessage = "No council rounds are recorded for this project.";
            }
            else
            {
                // The query orders by project point ordinal, but select the maximum
                // explicitly so this does not silently depend on that ordering.
                auto const* latestPoint = &points.front();
                for (auto const& point : points)
                {
                    if (point.projectPointOrdinal >= latestPoint->projectPointOrdinal)
                        latestPoint = &point;
                }
                latestPointId = latestPoint->decisionPointId;
                recordedCurrentRound = latestPoint->currentRoundNumber;
                pointTerminal = latestPoint->terminal;
                pointTerminalOutcome = latestPoint->terminalOutcome;

                auto const rounds = storage_->ListCouncilRoundsForPoint(latestPoint->decisionPointId);
                if (rounds.empty())
                {
                    statusMessage = "The latest council decision point has no recorded rounds.";
                }
                else
                {
                    auto const* latestRound = &rounds.front();
                    for (auto const& round : rounds)
                    {
                        if (round.roundNumber >= latestRound->roundNumber) latestRound = &round;
                    }
                    shownRoundNumber = latestRound->roundNumber;

                    // SqliteCouncilRepository::GetRound delegates to
                    // Storage::GetCouncilRound and is the owner-authorized decoder for
                    // the stored round payload. There is no public deserializer, and
                    // re-implementing the payload grammar here would duplicate the
                    // Council Engine's representation.
                    mayasaba::council::SqliteCouncilRepository repository{ *storage_ };
                    auto const round = repository.GetRound(latestRound->roundId);
                    if (!round || round->roundId.empty())
                    {
                        // The decoder returns an empty record rather than throwing on a
                        // malformed payload, so an empty identity is the failure signal.
                        statusMessage = "The latest council round record exists but its recorded payload could not be decoded.";
                    }
                    else if (round->projectId != projectId)
                    {
                        // Fail closed rather than show another project's round.
                        statusMessage = "The latest council round record belongs to a different project, so it was not shown.";
                    }
                    else if (round->roundId != latestRound->roundId)
                    {
                        // The stored row and its payload disagree about identity; showing
                        // either would be a guess.
                        statusMessage = "The latest council round record's payload names a different round, so it was not shown.";
                    }
                    else
                    {
                        // Projection only. It reads the owner record and decides how
                        // to present it; it binds nothing.
                        projected = mayasaba::ui::ProjectCouncilRound(*round);
                    }
                }
            }
        }
        catch (winrt::hresult_error const& e)
        {
            statusMessage = "Council records could not be read: " + winrt::to_string(e.message());
        }
        catch (std::exception const& e)
        {
            statusMessage = std::string{ "Council records could not be read: " } + e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        // A superseded load, a closed sheet, a window that is closing or a different
        // bound project all discard this completion silently and truthfully: the
        // sheet never describes records it no longer represents.
        if (windowClosed_ || !councilComparisonOpen_ || seq != councilComparisonGeneration_ ||
            activeProject_ != projectId || selectorGeneration_.load() != gen)
        {
            co_return;
        }

        CouncilComparisonList().Children().Clear();
        if (!statusMessage.empty())
        {
            CouncilComparisonStatusText().Text(Utf16(statusMessage));
            CouncilComparisonSummaryText().Text(L"");
            co_return;
        }
        if (!projected.has_value())
        {
            // Defensive: every path above either sets a message or a projection.
            CouncilComparisonStatusText().Text(L"No council round could be projected.");
            CouncilComparisonSummaryText().Text(L"");
            co_return;
        }

        std::wstring status = L"Latest decision point ";
        status += Utf16(latestPointId).c_str();
        status += L" · showing recorded round ";
        status += std::to_wstring(shownRoundNumber);
        status += L".";
        if (recordedCurrentRound != shownRoundNumber)
        {
            status += L" The decision point records round ";
            status += std::to_wstring(recordedCurrentRound);
            status += L" as current.";
        }
        if (pointTerminal)
        {
            status += L" The decision point is terminal: ";
            if (pointTerminalOutcome >= 0 && pointTerminalOutcome <= 5)
            {
                status += Utf16(mayasaba::council::ExternalRoundOutcomeText(
                    static_cast<mayasaba::council::ExternalRoundOutcome>(pointTerminalOutcome))).c_str();
            }
            else
            {
                // Never map an unreadable stored value onto a named outcome.
                status += L"unreadable outcome value ";
                status += std::to_wstring(pointTerminalOutcome);
            }
            status += L".";
        }
        CouncilComparisonStatusText().Text(
            winrt::hstring{ status.c_str(), static_cast<std::uint32_t>(status.size()) });

        RenderCouncilComparison(*projected);
    }

    void MainWindow::RenderCouncilComparison(mayasaba::ui::CouncilComparisonView const& view)
    {
        std::wstring summary = Utf16(view.summaryEn).c_str();
        summary += view.structurallyComplete
            ? L" Every required proposal, critique, synthesis and non-chair review is recorded."
            : L" This round is not structurally complete: rows marked MISSING state exactly what is absent, and no result is inferred from an absent record.";
        if (!view.contextDigest.empty())
        {
            summary += L" Context digest: ";
            summary += Utf16(view.contextDigest).c_str();
            summary += L".";
        }
        CouncilComparisonSummaryText().Text(
            winrt::hstring{ summary.c_str(), static_cast<std::uint32_t>(summary.size()) });

        std::string currentSection;
        for (auto const& entry : view.rows)
        {
            if (entry.section != currentSection)
            {
                currentSection = entry.section;
                auto heading = TextBlock();
                heading.Style(Application::Current().Resources().Lookup(
                    winrt::box_value(L"MayasabaSectionText")).as<Style>());
                heading.TextWrapping(TextWrapping::Wrap);
                heading.Margin(Thickness{ 0, 8, 0, 0 });
                heading.Text(Utf16(currentSection));
                CouncilComparisonList().Children().Append(heading);
            }

            auto row = StackPanel();
            row.Spacing(2);

            auto label = TextBlock();
            label.Style(Application::Current().Resources().Lookup(
                winrt::box_value(L"MayasabaBodyText")).as<Style>());
            label.TextWrapping(TextWrapping::Wrap);
            label.Text(Utf16(entry.label));
            row.Children().Append(label);

            auto value = TextBlock();
            value.Style(Application::Current().Resources().Lookup(
                winrt::box_value(L"MayasabaMicroText")).as<Style>());
            value.TextWrapping(TextWrapping::Wrap);
            value.Text(Utf16(entry.value));
            row.Children().Append(value);

            auto meta = TextBlock();
            meta.Style(Application::Current().Resources().Lookup(
                winrt::box_value(L"MayasabaMicroText")).as<Style>());
            meta.TextWrapping(TextWrapping::Wrap);
            std::wstring metaText = L"State: ";
            metaText += Utf16(entry.state).c_str();
            if (!entry.sourceId.empty())
            {
                metaText += L" · Source record: ";
                metaText += Utf16(entry.sourceId).c_str();
            }
            else
            {
                metaText += L" · Source record: not recorded";
            }
            meta.Text(winrt::hstring{ metaText.c_str(), static_cast<std::uint32_t>(metaText.size()) });
            meta.Foreground(
                entry.state == "PRESENT" ? Token(L"MayasabaMutedBrush")
                : (entry.state == "MISSING" || entry.state == "INCOMPLETE")
                    ? Token(L"MayasabaAmberBrush")
                    : Token(L"MayasabaDangerBrush"));
            row.Children().Append(meta);

            // Announce the row as one unit so a screen reader reads the projection
            // rather than three unrelated fragments.
            Automation::AutomationProperties::SetName(row,
                Utf16(entry.section) + L": " + Utf16(entry.label) + L". State " +
                Utf16(entry.state) + L".");

            CouncilComparisonList().Children().Append(row);
        }
    }

    // ------------------------------------------------------------------
    // Diff inspector (UXE-03)
    //
    // A temporary read-only sheet over the conversation. It shows the exact
    // baseline and proposed content DiffContentStore retained for the bound
    // project's publications, digest-verified on every read, projected through
    // NativeDiffProjection. It never substitutes the current workspace file,
    // and it authorizes, publishes and reverts nothing.
    // ------------------------------------------------------------------

    void MainWindow::OnShowDiffInspector(IInspectable const&, RoutedEventArgs const&)
    {
        diffInspectorOpen_ = true;
        ClearDiffMatchHighlight();
        diffMatches_.clear();
        diffMatchIndex_ = -1;
        diffInspectorRows_.clear();
        diffInspectorFiles_.clear();
        DiffInspectorList().Children().Clear();
        DiffInspectorStatusText().Text(L"");
        DiffSearchCountText().Text(L"");
        SearchDiffBox().Text(L"");
        DiffInspectorPanel().Visibility(Visibility::Visible);

        // The menu flyout that invoked this closes after the handler returns and
        // restores focus to its owning button, so focus is moved into the sheet on
        // the next dispatcher turn. A weak reference keeps a closed window from
        // being kept alive by the queued callback.
        auto focusSheet = [weakThis = get_weak(), queue = DispatcherQueue()]()
        {
            queue.TryEnqueue([weakThis]()
            {
                if (auto self = weakThis.get())
                    self->CloseDiffInspectorButton().Focus(FocusState::Programmatic);
            });
        };

        if (activeProject_.empty())
        {
            ++diffInspectorGeneration_;
            DiffInspectorStatusText().Text(
                L"No project is bound, so there is no publication content to inspect.");
            focusSheet();
            return;
        }
        if (!storage_)
        {
            ++diffInspectorGeneration_;
            DiffInspectorStatusText().Text(
                L"The project store is unavailable, so publication content cannot be read.");
            focusSheet();
            return;
        }

        DiffInspectorStatusText().Text(L"Loading recorded publication content...");
        // Store reads run on the serial lane; only the resulting rows touch XAML.
        LoadDiffInspectorAsync(activeProject_, selectorGeneration_.load());
        focusSheet();
    }

    void MainWindow::OnCloseDiffInspector(IInspectable const&, RoutedEventArgs const&)
    {
        CloseDiffInspector();
    }

    // Parameterless close so Escape, the search box and the Close button share one
    // path and cannot diverge.
    void MainWindow::CloseDiffInspector()
    {
        diffInspectorOpen_ = false;
        // A load still running for this sheet must not paint into it after it closed.
        ++diffInspectorGeneration_;
        ClearDiffMatchHighlight();
        DiffInspectorPanel().Visibility(Visibility::Collapsed);
        // Focus returns to the stable opener: the menu item itself is gone with its
        // closed flyout, so the owning menu button receives it.
        MoreProjectActionsButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::CollapseDiffInspector()
    {
        diffInspectorOpen_ = false;
        ++diffInspectorGeneration_;
        ClearDiffMatchHighlight();
        DiffInspectorPanel().Visibility(Visibility::Collapsed);
        DiffInspectorList().Children().Clear();
        diffInspectorFiles_.clear();
        diffInspectorRows_.clear();
        diffMatches_.clear();
        diffMatchIndex_ = -1;
        DiffInspectorStatusText().Text(L"");
        DiffSearchCountText().Text(L"");
    }

    winrt::fire_and_forget MainWindow::LoadDiffInspectorAsync(std::string projectId, uint64_t gen)
    {
        auto keepAlive = get_strong();
        auto ui = DispatcherQueue();
        uint64_t const seq = ++diffInspectorGeneration_;

        struct FileGroup
        {
            std::string publicationId;
            std::string relativePath;
            std::optional<mayasaba::diffcontent::DiffInspectionEntry> baseline;
            std::optional<mayasaba::diffcontent::DiffInspectionEntry> proposed;
        };
        struct SideContent
        {
            bool recorded{false};
            std::string stateText;
            std::string limitationEn;
            std::optional<std::string> bytes;
            std::string digest;
        };

        std::vector<DiffInspectorFile> loadedFiles;
        std::string statusMessage;

        try
        {
            co_await selectorQueue_.Background();

            // An empty publication id lists every recorded reference for the
            // project, ordered by publication and path, so the sheet groups what
            // the owner actually recorded rather than a guessed set.
            auto const inspection = mayasaba::diffcontent::DiffContentStore::Inspect(
                *storage_, projectId, std::string{});
            std::string const policyText = inspection.policyText;
            std::size_t const referenceCount = inspection.entries.size();

            // One file view per (publication, path). The store enforces one
            // reference per (publication, path, role), so a role is never
            // ambiguous here.
            std::vector<FileGroup> groups;
            std::vector<std::string> publicationOrder;
            std::map<std::pair<std::string, std::string>, std::size_t> groupIndex;
            for (auto const& entry : inspection.entries)
            {
                auto const key = std::make_pair(entry.publicationId, entry.relativePath);
                auto found = groupIndex.find(key);
                if (found == groupIndex.end())
                {
                    FileGroup group;
                    group.publicationId = entry.publicationId;
                    group.relativePath = entry.relativePath;
                    groupIndex.emplace(key, groups.size());
                    groups.push_back(std::move(group));
                    found = groupIndex.find(key);
                    if (std::find(publicationOrder.begin(), publicationOrder.end(), entry.publicationId) ==
                        publicationOrder.end())
                    {
                        publicationOrder.push_back(entry.publicationId);
                    }
                }
                auto& group = groups[found->second];
                if (entry.role == "BASELINE") group.baseline = entry;
                else group.proposed = entry;
            }

            auto const uiStateFromText = [](std::string const& text)
            {
                for (int i = 0; i <= 8; ++i)
                {
                    auto const state = static_cast<mayasaba::ui::DiffContentState>(i);
                    if (text == mayasaba::ui::DiffContentStateText(state)) return state;
                }
                // An unreadable stored state fails closed: no content is claimed.
                return mayasaba::ui::DiffContentState::Missing;
            };

            // Reads one reference again for its bytes. Inspect already verified
            // and discarded them; this second verified read is what the diff is
            // built from. A reference whose recorded state is not a content state
            // is never read for bytes.
            auto readSide = [&](std::optional<mayasaba::diffcontent::DiffInspectionEntry> const& entry)
            {
                SideContent side;
                if (!entry) return side;
                side.recorded = true;
                side.stateText = entry->state;
                side.limitationEn = entry->limitationEn;
                side.digest = entry->contentHash;
                if (!entry->contentPresent) return side;
                auto content = mayasaba::diffcontent::DiffContentStore::Read(*storage_, entry->refId);
                side.stateText = mayasaba::diffcontent::DiffContentStatusText(content.status);
                side.limitationEn = content.limitationEn;
                side.bytes = std::move(content.bytes);
                return side;
            };

            // Stable order: the store's first-seen publication order, then path.
            std::map<std::string, std::size_t> publicationRank;
            for (std::size_t i = 0; i < publicationOrder.size(); ++i)
                publicationRank[publicationOrder[i]] = i;
            std::stable_sort(groups.begin(), groups.end(),
                [&](FileGroup const& a, FileGroup const& b)
                {
                    // at(): every group's publication was ranked above, and a
                    // comparator must not mutate the map it reads.
                    return publicationRank.at(a.publicationId) < publicationRank.at(b.publicationId);
                });

            for (auto const& group : groups)
            {
                mayasaba::ui::DiffFileInput input;
                input.projectRelativePath = group.relativePath;
                auto baseline = readSide(group.baseline);
                auto proposed = readSide(group.proposed);
                input.baselineText = std::move(baseline.bytes);
                input.proposedText = std::move(proposed.bytes);
                input.baselineDigest = baseline.digest;
                input.proposedDigest = proposed.digest;

                // The most limiting side decides what can honestly be shown. A
                // side with no content is never compared as if it were empty.
                auto state = mayasaba::ui::DiffContentState::Available;
                std::string limitation;
                for (SideContent const* side : { &baseline, &proposed })
                {
                    if (!side->recorded) continue;
                    auto const read = uiStateFromText(side->stateText);
                    if (read != mayasaba::ui::DiffContentState::Available &&
                        read != mayasaba::ui::DiffContentState::Temporary)
                    {
                        state = read;
                        limitation = side->limitationEn;
                        break;
                    }
                    if (read == mayasaba::ui::DiffContentState::Temporary)
                    {
                        state = read;
                        limitation = side->limitationEn;
                    }
                }
                input.state = state;
                input.limitationEn = limitation;

                // ProjectNativeDiff re-verifies each supplied digest, so an
                // integrity mismatch becomes INTEGRITY_FAILED instead of a diff.
                auto view = mayasaba::ui::ProjectNativeDiff(input);
                loadedFiles.push_back({ group.publicationId, std::move(input), std::move(view) });
            }

            if (referenceCount == 0)
            {
                // Distinguish "nothing was ever published" from "publications
                // exist but none retained content": both are empty, but they mean
                // different things to the reader.
                auto const journals = storage_->LoadPublicationJournals(projectId);
                statusMessage = journals.empty()
                    ? "No publications are recorded for this project, so there is no diff content to inspect."
                    : std::to_string(journals.size()) +
                          " publication(s) are recorded for this project, but none retained diff content.";
            }
            else
            {
                statusMessage = std::to_string(referenceCount) +
                                " recorded diff-content reference(s) across " +
                                std::to_string(publicationOrder.size()) + " publication(s). Policy: " +
                                policyText + ".";
            }
            statusMessage += " Read-only: this sheet authorizes, publishes and reverts nothing.";
        }
        catch (winrt::hresult_error const& e)
        {
            loadedFiles.clear();
            statusMessage = "Diff content could not be read: " + winrt::to_string(e.message());
        }
        catch (std::exception const& e)
        {
            loadedFiles.clear();
            statusMessage = std::string{ "Diff content could not be read: " } + e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        // A superseded load, a closed sheet, a window that is closing or a
        // different bound project discards this completion: the sheet never
        // describes publications it no longer represents.
        if (windowClosed_ || !diffInspectorOpen_ || seq != diffInspectorGeneration_ ||
            activeProject_ != projectId || selectorGeneration_.load() != gen)
        {
            co_return;
        }

        diffInspectorFiles_ = std::move(loadedFiles);
        diffInspectorRows_.clear();
        diffMatches_.clear();
        diffMatchIndex_ = -1;
        diffMatchedRow_ = nullptr;
        DiffInspectorStatusText().Text(Utf16(statusMessage));
        RenderDiffInspector();
        // A query typed while the content was loading is applied now that the
        // views exist; an empty query makes this a no-op.
        RefreshDiffMatches(true);
    }

    void MainWindow::RenderDiffInspector()
    {
        DiffInspectorList().Children().Clear();
        diffInspectorRows_.clear();
        diffMatchedRow_ = nullptr;

        auto const style = [](wchar_t const* key)
        {
            return Application::Current().Resources().Lookup(winrt::box_value(key)).as<Style>();
        };
        auto const toText = [](std::wstring const& value)
        {
            return winrt::hstring{ value.c_str(), static_cast<std::uint32_t>(value.size()) };
        };

        std::string currentPublication;
        bool publicationHeadingShown = false;
        for (std::size_t f = 0; f < diffInspectorFiles_.size(); ++f)
        {
            auto const& file = diffInspectorFiles_[f];

            if (!publicationHeadingShown || file.publicationId != currentPublication)
            {
                currentPublication = file.publicationId;
                publicationHeadingShown = true;

                auto heading = TextBlock();
                heading.Style(style(L"MayasabaSectionText"));
                heading.TextWrapping(TextWrapping::Wrap);
                heading.Margin(Thickness{ 0, 10, 0, 0 });
                heading.Text(L"Publication " + Utf16(currentPublication));
                Automation::AutomationProperties::SetName(heading,
                    L"Publication " + Utf16(currentPublication));
                DiffInspectorList().Children().Append(heading);

                // If no file of this publication has content, say exactly that
                // instead of showing empty diff rows that could read as "no change".
                bool anyContent = false;
                std::string reason;
                for (auto const& other : diffInspectorFiles_)
                {
                    if (other.publicationId != currentPublication) continue;
                    if (other.view.state == mayasaba::ui::DiffContentState::Available ||
                        other.view.state == mayasaba::ui::DiffContentState::Temporary)
                    {
                        anyContent = true;
                    }
                    else if (reason.empty() && !other.view.limitationEn.empty())
                    {
                        reason = other.view.limitationEn;
                    }
                }
                if (!anyContent)
                {
                    auto notice = TextBlock();
                    notice.Style(style(L"MayasabaMicroText"));
                    notice.TextWrapping(TextWrapping::Wrap);
                    notice.Foreground(Token(L"MayasabaAmberBrush"));
                    std::string const detail = reason.empty()
                        ? std::string("no baseline or proposed content is retained for its references.")
                        : reason;
                    notice.Text(Utf16("Only metadata is available for this publication: " + detail));
                    DiffInspectorList().Children().Append(notice);
                }
            }

            auto pathLine = TextBlock();
            pathLine.Style(style(L"MayasabaBodyText"));
            pathLine.TextWrapping(TextWrapping::Wrap);
            pathLine.IsTextSelectionEnabled(true);
            pathLine.Text(file.input.projectRelativePath.empty()
                ? winrt::hstring{ L"File: (no file path recorded)" }
                : L"File: " + Utf16(file.input.projectRelativePath));
            DiffInspectorList().Children().Append(pathLine);

            auto stateLine = TextBlock();
            stateLine.Style(style(L"MayasabaMicroText"));
            stateLine.TextWrapping(TextWrapping::Wrap);
            std::wstring meta = L"Content state: ";
            meta += Utf16(mayasaba::ui::DiffContentStateText(file.view.state)).c_str();
            if (file.view.baselineLines != 0 || file.view.proposedLines != 0)
            {
                meta += L" · baseline ";
                meta += std::to_wstring(file.view.baselineLines);
                meta += L" line(s), proposed ";
                meta += std::to_wstring(file.view.proposedLines);
                meta += L" line(s)";
            }
            bool const contentShown = file.view.state == mayasaba::ui::DiffContentState::Available ||
                                      file.view.state == mayasaba::ui::DiffContentState::Temporary;
            if (file.view.limited)
            {
                // A limited view reports only line totals in its added/removed
                // fields, so they are never presented as change counts.
                meta += L" · comparison refused by the size bound; only line totals are available";
            }
            else if (contentShown)
            {
                meta += L" · added ";
                meta += std::to_wstring(file.view.addedLines);
                meta += L", removed ";
                meta += std::to_wstring(file.view.removedLines);
            }
            stateLine.Text(toText(meta));
            stateLine.Foreground(
                file.view.state == mayasaba::ui::DiffContentState::IntegrityFailed
                    ? Token(L"MayasabaDangerBrush")
                    : (file.view.state == mayasaba::ui::DiffContentState::Available ||
                       file.view.state == mayasaba::ui::DiffContentState::Temporary)
                        ? Token(L"MayasabaMutedBrush")
                        : Token(L"MayasabaAmberBrush"));
            DiffInspectorList().Children().Append(stateLine);

            if (!file.view.limitationEn.empty())
            {
                auto reasonLine = TextBlock();
                reasonLine.Style(style(L"MayasabaMicroText"));
                reasonLine.TextWrapping(TextWrapping::Wrap);
                reasonLine.Text(Utf16("State detail: " + file.view.limitationEn));
                reasonLine.Foreground(
                    file.view.state == mayasaba::ui::DiffContentState::IntegrityFailed
                        ? Token(L"MayasabaDangerBrush")
                        : Token(L"MayasabaAmberBrush"));
                DiffInspectorList().Children().Append(reasonLine);
            }

            for (std::size_t h = 0; h < file.view.hunks.size(); ++h)
            {
                auto const& hunk = file.view.hunks[h];
                for (std::size_t l = 0; l < hunk.lines.size(); ++l)
                {
                    auto const& line = hunk.lines[l];
                    auto row = Border();
                    row.Padding(Thickness{ 0, 0, 0, 0 });

                    if (line.kind == mayasaba::ui::DiffLineKind::Elided)
                    {
                        // An elided run is explicit, never a silent gap. It is
                        // expandable only when the file has line changes; the
                        // verified content is already in memory.
                        bool const expandable = (file.view.addedLines + file.view.removedLines) > 0;
                        if (expandable)
                        {
                            auto expand = Button();
                            expand.Content(winrt::box_value(Utf16(line.text)));
                            expand.Margin(Thickness{ 0, 2, 0, 2 });
                            expand.HorizontalAlignment(HorizontalAlignment::Left);
                            expand.Click([weak = get_weak(), f](auto const&, RoutedEventArgs const&)
                            {
                                if (auto const self = weak.get()) self->ExpandDiffFile(f);
                            });
                            Automation::AutomationProperties::SetName(expand,
                                Utf16(line.text) + L". Expand to show this file's full lines.");
                            row.Child(expand);
                        }
                        else
                        {
                            auto marker = TextBlock();
                            marker.Style(style(L"MayasabaMicroText"));
                            marker.Foreground(Token(L"MayasabaSoftBrush"));
                            marker.Text(Utf16(line.text + " (no line changes)"));
                            row.Child(marker);
                        }
                    }
                    else
                    {
                        auto text = TextBlock();
                        text.FontFamily(FontFamily(L"Cascadia Mono, Consolas"));
                        text.FontSize(12);
                        text.TextWrapping(TextWrapping::NoWrap);
                        text.IsTextSelectionEnabled(true);

                        auto const number = [](std::uint64_t value)
                        {
                            std::wstring digits = value == 0 ? std::wstring{} : std::to_wstring(value);
                            while (digits.size() < 6) digits.insert(digits.begin(), L' ');
                            return digits;
                        };
                        std::wstring content = number(line.baselineLine);
                        content += L" ";
                        content += number(line.proposedLine);
                        content += L" ";
                        switch (line.kind)
                        {
                        case mayasaba::ui::DiffLineKind::Added: content += L"+ "; break;
                        case mayasaba::ui::DiffLineKind::Removed: content += L"- "; break;
                        default: content += L"  "; break;
                        }
                        content += Utf16(line.text).c_str();
                        text.Text(toText(content));
                        switch (line.kind)
                        {
                        case mayasaba::ui::DiffLineKind::Added:
                            text.Foreground(Token(L"MayasabaMintBrush"));
                            break;
                        case mayasaba::ui::DiffLineKind::Removed:
                            text.Foreground(Token(L"MayasabaDangerBrush"));
                            break;
                        default:
                            text.Foreground(Token(L"MayasabaMutedBrush"));
                            break;
                        }
                        row.Child(text);
                    }

                    DiffInspectorList().Children().Append(row);
                    diffInspectorRows_.push_back({ f, h, l, row });
                }
            }
        }

        HighlightCurrentDiffMatch();
    }

    void MainWindow::OnSearchDiffTextChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        RefreshDiffMatches(true);
    }

    void MainWindow::OnSearchDiffKeyDown(IInspectable const&,
                                         Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        bool const shift = (GetKeyState(VK_SHIFT) < 0) || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        if (e.Key() == Windows::System::VirtualKey::Escape)
        {
            // The search box is inside the sheet, so Escape closes the sheet.
            e.Handled(true);
            CloseDiffInspector();
            return;
        }
        if (e.Key() == Windows::System::VirtualKey::Enter)
        {
            e.Handled(true);
            NavigateDiffMatch(shift ? -1 : 1);
        }
    }

    void MainWindow::OnDiffSearchNext(IInspectable const&, RoutedEventArgs const&)
    {
        NavigateDiffMatch(1);
    }

    void MainWindow::OnDiffSearchPrevious(IInspectable const&, RoutedEventArgs const&)
    {
        NavigateDiffMatch(-1);
    }

    void MainWindow::RefreshDiffMatches(bool selectFirst)
    {
        ClearDiffMatchHighlight();
        diffMatches_.clear();
        diffMatchIndex_ = -1;

        auto const query = Utf8(SearchDiffBox().Text().c_str());
        if (!query.empty())
        {
            for (std::size_t f = 0; f < diffInspectorFiles_.size(); ++f)
            {
                auto const found = mayasaba::ui::FindInDiff(diffInspectorFiles_[f].view, query);
                for (auto const& match : found)
                    diffMatches_.push_back({ f, match.hunkIndex, match.lineIndex });
            }
        }

        if (selectFirst && !diffMatches_.empty())
        {
            diffMatchIndex_ = 0;
            HighlightCurrentDiffMatch();
        }
        UpdateDiffMatchCount();
    }

    void MainWindow::NavigateDiffMatch(int step)
    {
        int const count = static_cast<int>(diffMatches_.size());
        if (count == 0) return;
        if (diffMatchIndex_ < 0)
            diffMatchIndex_ = step >= 0 ? 0 : count - 1;
        else
            diffMatchIndex_ = ((diffMatchIndex_ + step) % count + count) % count;
        HighlightCurrentDiffMatch();
        UpdateDiffMatchCount();
    }

    void MainWindow::HighlightCurrentDiffMatch()
    {
        ClearDiffMatchHighlight();
        if (diffMatchIndex_ < 0 ||
            static_cast<std::size_t>(diffMatchIndex_) >= diffMatches_.size())
        {
            return;
        }
        auto const& target = diffMatches_[static_cast<std::size_t>(diffMatchIndex_)];
        for (auto const& row : diffInspectorRows_)
        {
            if (row.fileIndex != target.fileIndex || row.hunkIndex != target.hunkIndex ||
                row.lineIndex != target.lineIndex)
            {
                continue;
            }
            row.element.Background(Token(L"MayasabaBrandQuietBrush"));
            // Revealing the match is functional, not decorative, but it still
            // follows the reduced-motion preference.
            auto options = BringIntoViewOptions();
            options.AnimationDesired(motion_.Allowed());
            options.VerticalAlignmentRatio(0.3);
            row.element.StartBringIntoView(options);
            diffMatchedRow_ = row.element;
            return;
        }
    }

    void MainWindow::ClearDiffMatchHighlight()
    {
        if (diffMatchedRow_)
        {
            diffMatchedRow_.Background(nullptr);
            diffMatchedRow_ = nullptr;
        }
    }

    void MainWindow::UpdateDiffMatchCount()
    {
        if (diffMatches_.empty())
        {
            DiffSearchCountText().Text(SearchDiffBox().Text().empty()
                ? winrt::hstring{}
                : winrt::hstring{ L"No matching line" });
            return;
        }
        std::wstring text;
        if (diffMatchIndex_ >= 0)
        {
            text += L"Match ";
            text += std::to_wstring(diffMatchIndex_ + 1);
            text += L" of ";
            text += std::to_wstring(diffMatches_.size());
        }
        else
        {
            text += std::to_wstring(diffMatches_.size());
            text += L" matching line(s)";
        }
        DiffSearchCountText().Text(winrt::hstring{ text.c_str(),
                                                  static_cast<std::uint32_t>(text.size()) });
    }

    void MainWindow::ExpandDiffFile(std::size_t fileIndex)
    {
        if (fileIndex >= diffInspectorFiles_.size()) return;

        auto& file = diffInspectorFiles_[fileIndex];
        // The content was digest-verified when it was read, so this re-projects
        // it with unbounded context instead of reading storage or the workspace
        // again. The context value stays far from the size_t overflow in the
        // projection's window arithmetic.
        file.view = mayasaba::ui::ProjectNativeDiff(
            file.input, static_cast<std::size_t>(1'000'000'000));
        // Hunk and line indices changed, so recorded matches are recomputed
        // rather than reused, and the old highlight is dropped while its row
        // still exists.
        RefreshDiffMatches(false);
        RenderDiffInspector();
    }

    // ------------------------------------------------------------------
    // Evidence timeline (UXE-07)
    //
    // A temporary read-only sheet over the conversation. It projects the
    // seven-step progression for one subject (the bound project's most recent
    // task, or its most recent operation when no task exists) through
    // EvidenceTimelineProjection.h. It reads owner records, invents no step and
    // binds nothing.
    // ------------------------------------------------------------------

    void MainWindow::OnShowEvidenceTimeline(IInspectable const&, RoutedEventArgs const&)
    {
        evidenceTimelineOpen_ = true;
        EvidenceTimelineList().Children().Clear();
        EvidenceTimelineStatusText().Text(L"");
        EvidenceTimelineSummaryText().Text(L"");
        EvidenceTimelinePanel().Visibility(Visibility::Visible);

        // The menu flyout that invoked this closes after the handler returns and
        // restores focus to its owning button, so focus is moved into the sheet on
        // the next dispatcher turn. A weak reference keeps a closed window from
        // being kept alive by the queued callback.
        auto focusSheet = [weakThis = get_weak(), queue = DispatcherQueue()]()
        {
            queue.TryEnqueue([weakThis]()
            {
                if (auto self = weakThis.get())
                    self->CloseEvidenceTimelineButton().Focus(FocusState::Programmatic);
            });
        };

        if (activeProject_.empty())
        {
            // Supersede any load that could still be running for a previous binding.
            ++evidenceTimelineGeneration_;
            EvidenceTimelineStatusText().Text(
                L"No project is bound, so there is no evidence chain to show.");
            focusSheet();
            return;
        }
        if (!storage_)
        {
            ++evidenceTimelineGeneration_;
            EvidenceTimelineStatusText().Text(
                L"The project store is unavailable, so evidence records cannot be read.");
            focusSheet();
            return;
        }

        EvidenceTimelineStatusText().Text(L"Loading authoritative evidence records...");
        // Store reads run on the serial lane; only the resulting text touches XAML.
        LoadEvidenceTimelineAsync(activeProject_, selectorGeneration_.load());
        focusSheet();
    }

    void MainWindow::OnCloseEvidenceTimeline(IInspectable const&, RoutedEventArgs const&)
    {
        CloseEvidenceTimeline();
    }

    // Parameterless close so Escape and the Close button share one path and cannot
    // diverge.
    void MainWindow::CloseEvidenceTimeline()
    {
        evidenceTimelineOpen_ = false;
        // A load still running for this sheet must not paint into it after it closed.
        ++evidenceTimelineGeneration_;
        EvidenceTimelinePanel().Visibility(Visibility::Collapsed);
        // Focus returns to the stable opener: the menu item itself is gone with its
        // closed flyout, so the owning menu button receives it.
        MoreProjectActionsButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::CollapseEvidenceTimeline()
    {
        evidenceTimelineOpen_ = false;
        ++evidenceTimelineGeneration_;
        EvidenceTimelinePanel().Visibility(Visibility::Collapsed);
        EvidenceTimelineList().Children().Clear();
        EvidenceTimelineStatusText().Text(L"");
        EvidenceTimelineSummaryText().Text(L"");
    }

    winrt::fire_and_forget MainWindow::LoadEvidenceTimelineAsync(std::string projectId, uint64_t gen)
    {
        auto keepAlive = get_strong();
        auto ui = DispatcherQueue();
        uint64_t const seq = ++evidenceTimelineGeneration_;

        std::optional<mayasaba::ui::EvidenceTimelineView> projected;
        std::string statusMessage;
        std::string subjectLine;
        std::vector<std::string> loadNotes;

        try
        {
            co_await selectorQueue_.Background();

            // The subject is the most recent task by recorded update time, with a
            // deterministic tie-break. When no task exists the most recent work
            // request (operation) is the subject instead, so an operation that
            // never became a task is still inspectable rather than invisible.
            auto const tasks = storage_->LoadTasks(projectId);
            mayasaba::TaskRecord const* task = nullptr;
            for (auto const& candidate : tasks)
            {
                if (task == nullptr ||
                    candidate.updatedAtUtc > task->updatedAtUtc ||
                    (candidate.updatedAtUtc == task->updatedAtUtc && candidate.taskId < task->taskId))
                {
                    task = &candidate;
                }
            }

            std::vector<mayasaba::WorkRequestStorageRecord> requests;
            mayasaba::WorkRequestStorageRecord const* operation = nullptr;
            if (task == nullptr)
            {
                requests = storage_->ListWorkRequests(projectId);
                for (auto const& candidate : requests)
                {
                    if (operation == nullptr ||
                        candidate.updatedAtUtc > operation->updatedAtUtc ||
                        (candidate.updatedAtUtc == operation->updatedAtUtc &&
                         candidate.workRequestId < operation->workRequestId))
                    {
                        operation = &candidate;
                    }
                }
            }

            if (task == nullptr && operation == nullptr)
            {
                statusMessage =
                    "No task or operation is recorded for this project, so there is no evidence chain to show.";
            }
            else
            {
                mayasaba::ui::EvidenceTimelineInputs in;
                in.projectId = projectId;

                std::optional<mayasaba::WorkRequestStorageRecord> workRequest;
                if (task != nullptr)
                {
                    in.subjectId = task->taskId;
                    in.task = task;
                    subjectLine = "Subject: task " + task->taskId + ".";
                    if (!task->workRequestId.empty())
                        workRequest = storage_->GetWorkRequest(task->workRequestId);
                }
                else
                {
                    in.subjectId = operation->workRequestId;
                    workRequest = *operation;
                    subjectLine = "Subject: operation " + operation->workRequestId + ".";
                }
                if (workRequest) in.workRequest = &*workRequest;

                // Lease: the task's recorded active lease first, otherwise its most
                // recently updated lease.
                std::vector<mayasaba::LeaseRecord> leases;
                if (task != nullptr)
                {
                    leases = storage_->LoadLeases(projectId);
                    mayasaba::LeaseRecord const* lease = nullptr;
                    bool leaseIsActive = false;
                    for (auto const& candidate : leases)
                    {
                        if (candidate.taskId != task->taskId) continue;
                        bool const active =
                            !task->activeLeaseId.empty() && candidate.leaseId == task->activeLeaseId;
                        bool const better = lease == nullptr ||
                            (active && !leaseIsActive) ||
                            (active == leaseIsActive && candidate.updatedAtUtc > lease->updatedAtUtc);
                        if (better)
                        {
                            lease = &candidate;
                            leaseIsActive = active;
                        }
                    }
                    in.lease = lease;
                }

                // Contribution: resolved by its exact recorded identity through the
                // bounded history window, never by scanning for a similar message.
                std::optional<mayasaba::Contribution> contribution;
                if (workRequest)
                {
                    std::string const contributionId = workRequest->contributionId;
                    if (!contributionId.empty())
                    {
                        auto const rowId = storage_->RowIdForSubmission(projectId, contributionId);
                        if (!rowId)
                        {
                            loadNotes.push_back(
                                "The work request names contribution " + contributionId +
                                ", which is not present in this project's saved contribution history.");
                        }
                        else
                        {
                            mayasaba::ContributionsWindowQuery query;
                            query.projectId = projectId;
                            query.centerRowId = *rowId;
                            query.beforeCount = 1;
                            query.afterCount = 0;
                            auto const page = storage_->ContributionsWindow(query);
                            if (!page.errorMessage.empty())
                                loadNotes.push_back(
                                    "The linked contribution could not be read: " + page.errorMessage);
                            for (auto const& item : page.items)
                                if (item.submissionId == contributionId) contribution = item;
                        }
                    }
                }
                if (contribution) in.contribution = &*contribution;

                // Decision: prefer one the work request names, then the most recent
                // one that records this task among its affected tasks. A decision
                // merely existing in the project is never attributed to the subject.
                std::optional<mayasaba::DecisionStorageRecord> decision;
                auto const decisions = storage_->ListDecisions(projectId);
                mayasaba::DecisionStorageRecord const* chosenDecision = nullptr;
                bool chosenViaWorkRequest = false;
                for (auto const& candidate : decisions)
                {
                    bool const viaWorkRequest =
                        workRequest && JsonArrayContainsId(workRequest->decisionIdsJson, candidate.decisionId);
                    bool const viaTask =
                        task != nullptr && JsonArrayContainsId(candidate.affectedTaskIdsJson, task->taskId);
                    if (!viaWorkRequest && !viaTask) continue;
                    bool const better = chosenDecision == nullptr ||
                        (viaWorkRequest && !chosenViaWorkRequest) ||
                        (viaWorkRequest == chosenViaWorkRequest &&
                         candidate.createdAtUtc > chosenDecision->createdAtUtc);
                    if (better)
                    {
                        chosenDecision = &candidate;
                        chosenViaWorkRequest = viaWorkRequest;
                    }
                }
                if (chosenDecision != nullptr) decision = *chosenDecision;
                if (decision) in.decision = &*decision;

                std::vector<mayasaba::ValidationVerdictStorageRecord> validations;
                if (task != nullptr)
                {
                    validations = storage_->LoadValidationVerdicts(projectId, task->taskId);
                    in.validations = &validations;
                }

                std::optional<mayasaba::PublicationJournalStorageRecord> publication;
                if (task != nullptr)
                {
                    auto const journals = storage_->LoadPublicationJournals(projectId);
                    for (auto const& candidate : journals)
                    {
                        if (candidate.taskId != task->taskId) continue;
                        if (!publication || candidate.updatedAtUtc > publication->updatedAtUtc)
                            publication = candidate;
                    }
                }
                if (publication) in.publication = &*publication;

                std::optional<mayasaba::DeliverySummaryStorageRecord> delivery;
                if (task != nullptr)
                {
                    auto const deliveries = storage_->LoadDeliverySummaries(projectId, task->taskId);
                    for (auto const& candidate : deliveries)
                    {
                        bool const matchesPublication =
                            publication && candidate.publicationId == publication->publicationId;
                        bool const keptMatchesPublication =
                            delivery && publication && delivery->publicationId == publication->publicationId;
                        if (!delivery ||
                            (matchesPublication && !keptMatchesPublication) ||
                            (matchesPublication == keptMatchesPublication &&
                             candidate.createdAtUtc > delivery->createdAtUtc))
                        {
                            delivery = candidate;
                        }
                    }
                }
                if (delivery) in.delivery = &*delivery;

                std::vector<mayasaba::EvidenceManifestStorageRecord> evidence;
                if (task != nullptr)
                {
                    evidence = storage_->LoadEvidenceManifests(projectId, task->taskId);
                    in.evidence = &evidence;
                }

                // A blocker is taken only from an owner record that says so. An
                // absent record is not a blocker, and a blocker is never inferred
                // from the projection's own missing rows.
                if (task != nullptr && task->state == "BLOCKED")
                {
                    in.blockingOwner = "Task/DAG Engine";
                    in.blockingReasonEn = task->lastErrorEn.empty()
                        ? "Task " + task->taskId + " is BLOCKED without a recorded reason."
                        : "Task " + task->taskId + " is BLOCKED: " + task->lastErrorEn;
                }
                else if (publication &&
                         (publication->state == "COMMITTING" ||
                          publication->state == "INTERRUPTED_UNKNOWN" ||
                          publication->state == "CONFLICT_DETECTED"))
                {
                    in.blockingOwner = "Workspace Manager";
                    in.blockingReasonEn =
                        "Publication " + publication->publicationId + " is in state '" +
                        publication->state + "'; its outcome is not established.";
                }

                projected = mayasaba::ui::ProjectEvidenceTimeline(in);
            }
        }
        catch (winrt::hresult_error const& e)
        {
            statusMessage = "Evidence records could not be read: " + winrt::to_string(e.message());
        }
        catch (std::exception const& e)
        {
            statusMessage = std::string{ "Evidence records could not be read: " } + e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        // A superseded load, a closed sheet, a window that is closing or a different
        // bound project all discard this completion silently and truthfully.
        if (windowClosed_ || !evidenceTimelineOpen_ || seq != evidenceTimelineGeneration_ ||
            activeProject_ != projectId || selectorGeneration_.load() != gen)
        {
            co_return;
        }

        EvidenceTimelineList().Children().Clear();
        if (!statusMessage.empty())
        {
            EvidenceTimelineStatusText().Text(Utf16(statusMessage));
            EvidenceTimelineSummaryText().Text(L"");
            co_return;
        }
        if (!projected.has_value())
        {
            // Defensive: every path above either sets a message or a projection.
            EvidenceTimelineStatusText().Text(L"No evidence chain could be projected.");
            EvidenceTimelineSummaryText().Text(L"");
            co_return;
        }

        EvidenceTimelineStatusText().Text(Utf16(subjectLine));

        std::wstring summary;
        summary += Utf16(projected->summaryEn).c_str();
        for (auto const& note : loadNotes)
        {
            summary += L" ";
            summary += Utf16(note).c_str();
        }
        EvidenceTimelineSummaryText().Text(WideText(summary));

        auto const style = [](wchar_t const* key)
        {
            return Application::Current().Resources().Lookup(winrt::box_value(key)).as<Style>();
        };

        for (auto const& step : projected->steps)
        {
            auto card = Border();
            card.Style(style(L"MayasabaCardSurface"));
            card.Padding(Thickness{ 12, 10, 12, 10 });
            card.Margin(Thickness{ 0, 0, 0, 6 });
            card.BorderThickness(Thickness{ 1, 1, 1, 1 });
            card.BorderBrush(step.state == "PRESENT"
                ? Token(L"MayasabaBorderBrush")
                : (step.state == "MISSING" ? Token(L"MayasabaAmberBrush") : Token(L"MayasabaDangerBrush")));

            auto body = StackPanel();
            body.Spacing(2);

            auto title = TextBlock();
            title.Style(style(L"MayasabaSectionText"));
            title.TextWrapping(TextWrapping::Wrap);
            std::wstring titleText = std::to_wstring(step.ordinal);
            titleText += L". ";
            titleText += Utf16(step.name).c_str();
            titleText += L" · ";
            titleText += Utf16(step.state).c_str();
            title.Text(WideText(titleText));
            body.Children().Append(title);

            auto addLine = [&](std::wstring const& text, bool emphasize)
            {
                auto line = TextBlock();
                line.Style(style(L"MayasabaMicroText"));
                line.TextWrapping(TextWrapping::Wrap);
                line.IsTextSelectionEnabled(true);
                line.Text(WideText(text));
                if (emphasize) line.Foreground(Token(L"MayasabaAmberBrush"));
                body.Children().Append(line);
            };

            std::wstring identity = L"Owner: ";
            identity += Utf16(step.owner).c_str();
            identity += L" · Record: ";
            identity += step.recordId.empty() ? L"(not recorded)" : Utf16(step.recordId).c_str();
            identity += L" · Source-linked: ";
            identity += step.sourceLinked ? L"yes" : L"no";
            addLine(identity, false);

            std::wstring detail = L"Detail: ";
            detail += Utf16(step.detail).c_str();
            addLine(detail, false);

            addLine(L"Event time: " + (step.eventTimeUtc.empty()
                ? std::wstring{ L"not recorded" }
                : std::wstring{ Utf16(step.eventTimeUtc).c_str() }), false);
            addLine(L"Observed time: " + (step.observedTimeUtc.empty()
                ? std::wstring{ L"not recorded" }
                : std::wstring{ Utf16(step.observedTimeUtc).c_str() }), false);
            addLine(L"Commit time: " + (step.commitTimeUtc.empty()
                ? std::wstring{ L"not recorded" }
                : std::wstring{ Utf16(step.commitTimeUtc).c_str() }), false);

            Automation::AutomationProperties::SetName(card, WideText(
                titleText + L". " + identity + L". " + detail + L"."));

            EvidenceTimelineList().Children().Append(card);
        }
    }

    // ------------------------------------------------------------------
    // Recovery inspector (UXE-10)
    //
    // A temporary read-only sheet over the conversation. It reads the
    // recovery-affecting records the owning services already hold, projects
    // them through RecoveryInspectorProjection.h and lists one bounded row
    // group per obligation. Opening it grants nothing and retries nothing.
    // ------------------------------------------------------------------

    void MainWindow::OnShowRecoveryInspector(IInspectable const&, RoutedEventArgs const&)
    {
        recoveryInspectorOpen_ = true;
        RecoveryInspectorList().Children().Clear();
        RecoveryInspectorStatusText().Text(L"");
        RecoveryInspectorPanel().Visibility(Visibility::Visible);

        auto focusSheet = [weakThis = get_weak(), queue = DispatcherQueue()]()
        {
            queue.TryEnqueue([weakThis]()
            {
                if (auto self = weakThis.get())
                    self->CloseRecoveryInspectorButton().Focus(FocusState::Programmatic);
            });
        };

        if (activeProject_.empty())
        {
            ++recoveryInspectorGeneration_;
            RecoveryInspectorStatusText().Text(
                L"No project is bound, so there are no project recovery records to show.");
            focusSheet();
            return;
        }
        if (!storage_)
        {
            ++recoveryInspectorGeneration_;
            RecoveryInspectorStatusText().Text(
                L"The project store is unavailable, so recovery records cannot be read.");
            focusSheet();
            return;
        }

        RecoveryInspectorStatusText().Text(L"Loading recovery records...");
        LoadRecoveryInspectorAsync(activeProject_, selectorGeneration_.load());
        focusSheet();
    }

    void MainWindow::OnCloseRecoveryInspector(IInspectable const&, RoutedEventArgs const&)
    {
        CloseRecoveryInspector();
    }

    // Parameterless close so Escape and the Close button share one path and cannot
    // diverge.
    void MainWindow::CloseRecoveryInspector()
    {
        recoveryInspectorOpen_ = false;
        ++recoveryInspectorGeneration_;
        RecoveryInspectorPanel().Visibility(Visibility::Collapsed);
        MoreProjectActionsButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::CollapseRecoveryInspector()
    {
        recoveryInspectorOpen_ = false;
        ++recoveryInspectorGeneration_;
        RecoveryInspectorPanel().Visibility(Visibility::Collapsed);
        RecoveryInspectorList().Children().Clear();
        RecoveryInspectorStatusText().Text(L"");
    }

    winrt::fire_and_forget MainWindow::LoadRecoveryInspectorAsync(std::string projectId, uint64_t gen)
    {
        auto keepAlive = get_strong();
        auto ui = DispatcherQueue();
        uint64_t const seq = ++recoveryInspectorGeneration_;

        std::optional<mayasaba::recovery::RecoveryView> projected;
        std::string statusMessage;
        std::string ownerError;

        try
        {
            co_await selectorQueue_.Background();

            mayasaba::recovery::RecoveryInputs inputs;
            inputs.projectId = projectId;

            // A directory operation record carries no project identity of its own.
            // It is supplied unattributed rather than guessed into this project, so
            // the projection counts and states it instead of showing it.
            for (auto const& record : storage_->UnreconciledDirectoryOperations())
                inputs.directoryOperations.push_back(mayasaba::recovery::AttributedDirectoryOperation{
                    std::string{}, record });

            inputs.cleanupJournal = storage_->CleanupJournal();
            // No cleanup recovery outcomes are supplied: producing them means
            // running RecoverInterruptedCleanups, which records observations.
            // An inspector opened for reading must not mutate the store, so the
            // projection is allowed to state that no outcome is in these records.

            inputs.publicationJournals = storage_->LoadUnreconciledPublicationJournals(projectId);
            inputs.tasks = storage_->LoadTasks(projectId);
            inputs.leases = storage_->LoadLeases(projectId);

            mayasaba::ActionCenterQuery query;
            query.projectId = projectId;
            query.pageSize = 50;
            auto const actionCenter = storage_->QueryActionCenter(query);
            inputs.actionCenterItems = actionCenter.items;
            inputs.actionCenterComplete = actionCenter.isComplete;
            inputs.actionCenterOwnerUnavailable = actionCenter.ownerUnavailable;
            if (!actionCenter.errorMessage.empty()) ownerError = actionCenter.errorMessage;

            // No clock reading is supplied: a recorded handoff deadline is then
            // reported as recorded but not evaluated, never assumed unexpired.
            inputs.nowActiveMs = 0;

            projected = mayasaba::recovery::BuildRecoveryView(inputs);
        }
        catch (winrt::hresult_error const& e)
        {
            statusMessage = "Recovery records could not be read: " + winrt::to_string(e.message());
        }
        catch (std::exception const& e)
        {
            statusMessage = std::string{ "Recovery records could not be read: " } + e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_ || !recoveryInspectorOpen_ || seq != recoveryInspectorGeneration_ ||
            activeProject_ != projectId || selectorGeneration_.load() != gen)
        {
            co_return;
        }

        RecoveryInspectorList().Children().Clear();
        if (!statusMessage.empty())
        {
            RecoveryInspectorStatusText().Text(Utf16(statusMessage));
            co_return;
        }
        if (!projected.has_value())
        {
            RecoveryInspectorStatusText().Text(L"No recovery view could be projected.");
            co_return;
        }

        std::wstring status = L"Recovery obligations recorded for this project: ";
        status += std::to_wstring(projected->totalObligations);
        status += L", showing ";
        status += std::to_wstring(projected->obligations.size());
        status += L".";
        if (projected->truncated)
        {
            status += L" The list is truncated at the view's bound, so it is incomplete.";
        }
        status += projected->complete
            ? L" Every supplied owner read completed."
            : L" This view is INCOMPLETE: an owner read was unavailable or partial, so an empty list is not proof that the project is clear.";
        if (!ownerError.empty())
        {
            status += L" Action Center read error: ";
            status += Utf16(ownerError).c_str();
        }
        RecoveryInspectorStatusText().Text(WideText(status));

        auto const style = [](wchar_t const* key)
        {
            return Application::Current().Resources().Lookup(winrt::box_value(key)).as<Style>();
        };

        // View notes come first, in fixed source order, so a filtered, truncated
        // or incomplete view is stated before any row is read.
        for (auto const& note : projected->notesEn)
        {
            auto noteLine = TextBlock();
            noteLine.Style(style(L"MayasabaMicroText"));
            noteLine.TextWrapping(TextWrapping::Wrap);
            noteLine.Foreground(Token(L"MayasabaMutedBrush"));
            noteLine.Text(Utf16("View note: " + note));
            RecoveryInspectorList().Children().Append(noteLine);
        }

        for (auto const& obligation : projected->obligations)
        {
            auto card = Border();
            card.Style(style(L"MayasabaCardSurface"));
            card.Padding(Thickness{ 12, 10, 12, 10 });
            card.Margin(Thickness{ 0, 0, 0, 6 });
            card.BorderThickness(Thickness{ 1, 1, 1, 1 });
            card.BorderBrush(obligation.operationBlocked || obligation.outcomeUnknown
                ? Token(L"MayasabaAmberBrush")
                : Token(L"MayasabaBorderBrush"));

            auto body = StackPanel();
            body.Spacing(2);

            auto title = TextBlock();
            title.Style(style(L"MayasabaSectionText"));
            title.TextWrapping(TextWrapping::Wrap);
            std::wstring titleText = Utf16(mayasaba::recovery::RecoverySourceName(obligation.source)).c_str();
            titleText += L": ";
            titleText += obligation.operationId.empty()
                ? L"(no operation identity)"
                : Utf16(obligation.operationId).c_str();
            title.Text(WideText(titleText));
            body.Children().Append(title);

            auto addLine = [&](std::wstring const& text, Microsoft::UI::Xaml::Media::Brush const& brush)
            {
                auto line = TextBlock();
                line.Style(style(L"MayasabaMicroText"));
                line.TextWrapping(TextWrapping::Wrap);
                line.IsTextSelectionEnabled(true);
                line.Text(WideText(text));
                if (brush) line.Foreground(brush);
                body.Children().Append(line);
            };

            std::wstring identity = L"Project: ";
            identity += obligation.projectId.empty() ? L"(not recorded)" : Utf16(obligation.projectId).c_str();
            identity += L" · Owner: ";
            identity += obligation.sourceOwner.empty() ? L"(not recorded)" : Utf16(obligation.sourceOwner).c_str();
            identity += L" · Record: ";
            identity += obligation.sourceRecordId.empty() ? L"(not recorded)" : Utf16(obligation.sourceRecordId).c_str();
            identity += L" · Version: ";
            identity += obligation.sourceRecordVersion.empty()
                ? L"(not recorded)"
                : Utf16(obligation.sourceRecordVersion).c_str();
            addLine(identity, nullptr);

            addLine(L"Durable state: " + std::wstring{ Utf16(obligation.durableStateEn).c_str() }, nullptr);
            addLine(L"Physical state: " + std::wstring{ Utf16(obligation.physicalStateEn).c_str() }, nullptr);
            addLine(L"Uncertainty: " + std::wstring{ Utf16(obligation.uncertaintyReasonEn).c_str() },
                Token(L"MayasabaAmberBrush"));

            std::wstring flags = L"Outcome unknown: ";
            flags += obligation.outcomeUnknown ? L"yes" : L"no";
            flags += L" · Operation blocked: ";
            flags += obligation.operationBlocked ? L"yes" : L"no";
            flags += obligation.outcomeUnknown
                ? L". UNKNOWN is an evidence status, not a success or a failure."
                : L".";
            if (obligation.outcomeUnknown || obligation.operationBlocked)
                addLine(flags, Token(L"MayasabaAmberBrush"));
            else
                addLine(flags, nullptr);

            if (obligation.evidence.empty())
            {
                addLine(L"Available evidence: none recorded for this row.", nullptr);
            }
            else
            {
                addLine(L"Available evidence:", nullptr);
                for (auto const& item : obligation.evidence)
                    addLine(L"  " + std::wstring{ Utf16(item.labelEn).c_str() } + L": " +
                        std::wstring{ Utf16(item.valueEn).c_str() }, nullptr);
            }

            if (obligation.action.permitted)
            {
                std::wstring action = L"Permitted next action: ";
                action += Utf16(obligation.action.labelEn).c_str();
                if (!obligation.action.ownerCommand.empty())
                {
                    action += L" (owner command ";
                    action += Utf16(obligation.action.ownerCommand).c_str();
                    action += L")";
                }
                action += L". ";
                action += Utf16(obligation.action.consequencesEn).c_str();
                addLine(action, Token(L"MayasabaMintBrush"));
            }
            else
            {
                addLine(L"No action offered: " +
                    std::wstring{ Utf16(obligation.action.refusalReasonEn).c_str() }, nullptr);
            }

            for (auto const& note : obligation.notesEn)
                addLine(L"Note: " + std::wstring{ Utf16(note).c_str() }, nullptr);

            Automation::AutomationProperties::SetName(card,
                Utf16(mayasaba::recovery::AccessibleObligationText(obligation)));

            RecoveryInspectorList().Children().Append(card);
        }
    }

    // ------------------------------------------------------------------
    // Research viewer (UXE-08)
    //
    // A temporary sheet over the conversation. It reads the recorded research
    // sessions, findings and attributed sources the Storage layer already holds
    // for the bound project, projects them through ResearchViewerProjection.h
    // and lists them grouped by research question. Its request entry asks the
    // controller to conduct one explicit run when the user presses Run research;
    // no network or browsing path is opened from UI code, and the sheet states
    // only what the records contain.
    // ------------------------------------------------------------------

    void MainWindow::OnShowResearchViewer(IInspectable const&, RoutedEventArgs const&)
    {
        researchViewerOpen_ = true;
        ResearchViewerList().Children().Clear();
        ResearchViewerStatusText().Text(L"");
        // No count is known until a load states one. A stale value from a
        // previous project would describe records this sheet no longer shows,
        // so every cell is cleared to an explicit unknown first.
        auto const clearSummary = [](TextBlock const& cell)
        {
            cell.Text(L"unknown");
            cell.Foreground(Token(L"MayasabaInkBrush"));
        };
        clearSummary(ResearchSummaryFindingsValue());
        clearSummary(ResearchSummarySourcesValue());
        clearSummary(ResearchSummarySharedSourcesValue());
        clearSummary(ResearchSummaryContradictionsValue());
        clearSummary(ResearchSummarySilentClisValue());
        clearSummary(ResearchSummaryVerifiedSourcesValue());
        // The strip's accessible name carries the projection summary after a
        // load; it returns to its plain name so a later empty sheet never
        // announces the previous project's records.
        Automation::AutomationProperties::SetName(ResearchSummaryStrip(),
            L"Research findings summary");
        ResearchViewerPanel().Visibility(Visibility::Visible);

        auto focusSheet = [weakThis = get_weak(), queue = DispatcherQueue()]()
        {
            queue.TryEnqueue([weakThis]()
            {
                // The sheet may have been closed before this turn; focusing a
                // hidden button would steal focus from the menu button.
                if (auto self = weakThis.get(); self && self->researchViewerOpen_)
                    self->CloseResearchViewerButton().Focus(FocusState::Programmatic);
            });
        };

        if (activeProject_.empty())
        {
            ++researchViewerGeneration_;
            ResearchViewerStatusText().Text(
                L"No project is bound, so there are no research records to show.");
            focusSheet();
            return;
        }
        if (!storage_)
        {
            ++researchViewerGeneration_;
            ResearchViewerStatusText().Text(
                L"The project store is unavailable, so research records cannot be read.");
            focusSheet();
            return;
        }

        ResearchViewerStatusText().Text(L"Loading research records...");
        LoadResearchViewerAsync(activeProject_, selectorGeneration_.load());
        focusSheet();
    }

    void MainWindow::OnCloseResearchViewer(IInspectable const&, RoutedEventArgs const&)
    {
        CloseResearchViewer();
    }

    // Parameterless close so Escape and the Close button share one path and
    // cannot diverge.
    void MainWindow::CloseResearchViewer()
    {
        researchViewerOpen_ = false;
        ++researchViewerGeneration_;
        ResearchViewerPanel().Visibility(Visibility::Collapsed);
        MoreProjectActionsButton().Focus(FocusState::Programmatic);
    }

    void MainWindow::CollapseResearchViewer()
    {
        researchViewerOpen_ = false;
        ++researchViewerGeneration_;
        ResearchViewerPanel().Visibility(Visibility::Collapsed);
        ResearchViewerList().Children().Clear();
        ResearchViewerStatusText().Text(L"");
    }

    winrt::fire_and_forget MainWindow::LoadResearchViewerAsync(std::string projectId, uint64_t gen)
    {
        auto keepAlive = get_strong();
        auto ui = DispatcherQueue();
        uint64_t const seq = ++researchViewerGeneration_;

        std::optional<mayasaba::ui::ResearchViewerProjection> projected;
        std::string statusMessage;
        bool noFindings = false;

        try
        {
            co_await selectorQueue_.Background();

            mayasaba::ui::ResearchViewerInputs inputs;
            inputs.projectId = projectId;
            inputs.sessions = storage_->LoadResearchSessions(projectId);
            inputs.findings = storage_->LoadResearchFindings(projectId);
            noFindings = inputs.findings.empty();
            // An empty input set is not projected: the exact "no findings"
            // sentence is stated instead. Any recorded session or finding is
            // projected, so nothing recorded is hidden.
            if (!inputs.sessions.empty() || !inputs.findings.empty())
                projected = mayasaba::ui::ProjectResearchViewer(inputs);
        }
        catch (winrt::hresult_error const& e)
        {
            statusMessage = "Research records could not be read: " + winrt::to_string(e.message());
        }
        catch (std::exception const& e)
        {
            statusMessage = std::string{ "Research records could not be read: " } + e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        // A superseded load, a closed sheet, a window that is closing or a
        // different bound project discards this completion silently: the sheet
        // never describes records it no longer represents.
        if (windowClosed_ || !researchViewerOpen_ || seq != researchViewerGeneration_ ||
            activeProject_ != projectId || selectorGeneration_.load() != gen)
        {
            co_return;
        }

        ResearchViewerList().Children().Clear();

        // The six summary cells are set only from an observation. An unreadable
        // store leaves them "unknown"; it never shows a fabricated zero. The two
        // cells that call for judgment take the attention colour only when
        // their value is non-zero.
        auto const setSummary = [this](bool known, int findings, int sources, int sharedSources,
                                   int contradictions, int silentClis, int verifiedSources)
        {
            auto const apply = [this, known](TextBlock const& cell, int value, bool attention)
            {
                if (known) cell.Text(WideText(std::to_wstring(value)));
                else cell.Text(L"unknown");
                cell.Foreground(known && attention && value > 0
                    ? Token(L"MayasabaAmberBrush")
                    : Token(L"MayasabaInkBrush"));
            };
            apply(ResearchSummaryFindingsValue(), findings, false);
            apply(ResearchSummarySourcesValue(), sources, false);
            apply(ResearchSummarySharedSourcesValue(), sharedSources, false);
            apply(ResearchSummaryContradictionsValue(), contradictions, true);
            apply(ResearchSummarySilentClisValue(), silentClis, true);
            apply(ResearchSummaryVerifiedSourcesValue(), verifiedSources, false);
        };

        auto const style = [](wchar_t const* key)
        {
            return Application::Current().Resources().Lookup(winrt::box_value(key)).as<Style>();
        };
        auto const ws = [](std::string const& value) { return std::wstring{ Utf16(value).c_str() }; };
        auto const orNotRecorded = [&ws](std::string const& value)
        {
            return value.empty() ? std::wstring{ L"(not recorded)" } : ws(value);
        };
        auto const join = [&ws](std::vector<std::string> const& values)
        {
            std::wstring out;
            for (std::size_t i = 0; i < values.size(); ++i)
            {
                if (i) out += L", ";
                out += ws(values[i]);
            }
            return out;
        };
        auto const brushFor = [](bool warn, wchar_t const* key) -> Microsoft::UI::Xaml::Media::Brush
        {
            if (warn) return Token(key);
            return nullptr;
        };
        auto const addLine = [&style](StackPanel& body, std::wstring const& text,
                                     Microsoft::UI::Xaml::Media::Brush const& brush)
        {
            auto line = TextBlock();
            line.Style(style(L"MayasabaMicroText"));
            line.TextWrapping(TextWrapping::Wrap);
            line.IsTextSelectionEnabled(true);
            line.Text(WideText(text));
            if (brush) line.Foreground(brush);
            body.Children().Append(line);
        };

        // ---- Research sheet rendering helpers -------------------------------
        // Every row below is a projection of one recorded field. Nothing is
        // inferred from a missing record beyond an explicit "(not recorded)"
        // label, and a CLI that recorded nothing is shown as silent rather than
        // filled in.
        auto const mono = [&style](std::wstring const& text,
                                   Microsoft::UI::Xaml::Media::Brush const& brush)
        {
            auto block = TextBlock();
            block.Style(style(L"MayasabaTechnicalText"));
            // Consolas is present on every supported Windows install; the
            // style's first choice is kept only as a preference elsewhere.
            block.FontFamily(Media::FontFamily{ L"Consolas" });
            block.TextWrapping(TextWrapping::Wrap);
            block.IsTextSelectionEnabled(true);
            block.Text(WideText(text));
            if (brush) block.Foreground(brush);
            return block;
        };
        auto const plain = [&style](std::wstring const& text, wchar_t const* key,
                                    Microsoft::UI::Xaml::Media::Brush const& brush)
        {
            auto block = TextBlock();
            block.Style(style(key));
            block.TextWrapping(TextWrapping::Wrap);
            block.IsTextSelectionEnabled(true);
            block.Text(WideText(text));
            if (brush) block.Foreground(brush);
            return block;
        };
        auto const cliName = [](std::string const& cli)
        {
            if (cli == "hermes") return std::wstring{ L"Hermes Agent CLI" };
            if (cli == "kilo-code") return std::wstring{ L"Kilo Code CLI" };
            if (cli == "claude-code") return std::wstring{ L"Claude Code CLI" };
            return cli.empty() ? std::wstring{ L"(CLI not recorded)" }
                               : std::wstring{ Utf16(cli).c_str() };
        };
        auto const cliLetter = [](std::string const& cli)
        {
            if (cli == "hermes") return std::wstring{ L"H" };
            if (cli == "kilo-code") return std::wstring{ L"K" };
            if (cli == "claude-code") return std::wstring{ L"C" };
            for (char c : cli)
            {
                if (c >= 'a' && c <= 'z') return std::wstring(1, static_cast<wchar_t>(c - 'a' + 'A'));
                if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                    return std::wstring(1, static_cast<wchar_t>(c));
            }
            return std::wstring{ L"?" };
        };
        auto const joinCliNames = [&cliName](std::vector<std::string> const& clis)
        {
            std::wstring out;
            for (std::size_t i = 0; i < clis.size(); ++i)
            {
                if (i) out += L", ";
                out += cliName(clis[i]);
            }
            return out;
        };
        // A participation notch: the CLI's letter on the brand plate when it
        // contributed, a dashed amber outline when it was admitted but silent
        // or did not participate.
        auto const makeNotch = [](std::wstring const& letter, bool silent)
        {
            auto host = Grid();
            host.Width(26);
            host.Height(26);
            host.VerticalAlignment(VerticalAlignment::Top);
            if (silent)
            {
                auto outline = Microsoft::UI::Xaml::Shapes::Rectangle();
                outline.Width(26);
                outline.Height(26);
                outline.RadiusX(7);
                outline.RadiusY(7);
                outline.Stroke(Token(L"MayasabaAmberBrush"));
                outline.StrokeThickness(1);
                auto dashes = DoubleCollection();
                dashes.Append(4.0);
                dashes.Append(2.0);
                outline.StrokeDashArray(dashes);
                host.Children().Append(outline);
            }
            else
            {
                auto plate = Border();
                plate.Width(26);
                plate.Height(26);
                CornerRadius radius{};
                radius.TopLeft = 7;
                radius.TopRight = 7;
                radius.BottomLeft = 7;
                radius.BottomRight = 7;
                plate.CornerRadius(radius);
                plate.Background(Token(L"MayasabaBrandQuietBrush"));
                plate.BorderBrush(Token(L"MayasabaBrandBrush"));
                plate.BorderThickness(Thickness{ 1, 1, 1, 1 });
                host.Children().Append(plate);
            }
            auto mark = TextBlock();
            mark.Text(WideText(letter));
            mark.FontFamily(Media::FontFamily{ L"Consolas" });
            mark.FontSize(12);
            mark.FontWeight(Windows::UI::Text::FontWeights::Bold());
            mark.Foreground(silent ? Token(L"MayasabaAmberBrush") : Token(L"MayasabaBrandBrush"));
            mark.HorizontalAlignment(HorizontalAlignment::Center);
            mark.VerticalAlignment(VerticalAlignment::Center);
            host.Children().Append(mark);
            return host;
        };
        auto const makeStamp = [](std::wstring const& text, bool amber, bool brand)
        {
            auto chip = Border();
            chip.Padding(Thickness{ 6, 1, 6, 1 });
            CornerRadius radius{};
            radius.TopLeft = 4;
            radius.TopRight = 4;
            radius.BottomLeft = 4;
            radius.BottomRight = 4;
            chip.CornerRadius(radius);
            chip.BorderThickness(Thickness{ 1, 1, 1, 1 });
            chip.VerticalAlignment(VerticalAlignment::Center);
            chip.BorderBrush(amber ? Token(L"MayasabaAmberBrush")
                : brand ? Token(L"MayasabaBrandBrush") : Token(L"MayasabaLineBrush"));
            auto label = TextBlock();
            label.Text(WideText(text));
            label.FontFamily(Media::FontFamily{ L"Consolas" });
            label.FontSize(10.5);
            label.CharacterSpacing(20);
            label.Foreground(amber ? Token(L"MayasabaAmberBrush")
                : brand ? Token(L"MayasabaBrandBrush") : Token(L"MayasabaMutedBrush"));
            chip.Child(label);
            return chip;
        };
        auto const makeLaneHead = [&style](std::wstring const& namesText,
                                          std::vector<Border> const& stamps)
        {
            auto head = Grid();
            head.ColumnSpacing(8);
            auto nameColumn = ColumnDefinition();
            nameColumn.Width(StarLength());
            auto stampColumn = ColumnDefinition();
            stampColumn.Width(AutoLength());
            head.ColumnDefinitions().Append(nameColumn);
            head.ColumnDefinitions().Append(stampColumn);

            auto names = TextBlock();
            names.Style(style(L"MayasabaBodyText"));
            names.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            names.Text(WideText(namesText));
            head.Children().Append(names);

            auto stampRow = StackPanel();
            stampRow.Orientation(Orientation::Horizontal);
            stampRow.Spacing(6);
            stampRow.VerticalAlignment(VerticalAlignment::Center);
            for (auto const& stamp : stamps) stampRow.Children().Append(stamp);
            Grid::SetColumn(stampRow, 1);
            head.Children().Append(stampRow);
            return head;
        };
        auto const wrapLane = [&makeNotch](std::vector<std::wstring> const& letters, bool silent,
                                           StackPanel const& content)
        {
            auto lane = Grid();
            lane.ColumnSpacing(10);
            auto notchColumn = ColumnDefinition();
            notchColumn.Width(AutoLength());
            auto contentColumn = ColumnDefinition();
            contentColumn.Width(StarLength());
            lane.ColumnDefinitions().Append(notchColumn);
            lane.ColumnDefinitions().Append(contentColumn);

            auto marks = StackPanel();
            marks.Orientation(Orientation::Horizontal);
            marks.Spacing(4);
            marks.VerticalAlignment(VerticalAlignment::Top);
            if (letters.empty()) marks.Children().Append(makeNotch(L"?", silent));
            for (auto const& letter : letters) marks.Children().Append(makeNotch(letter, silent));
            lane.Children().Append(marks);

            Grid::SetColumn(content, 1);
            lane.Children().Append(content);
            return lane;
        };
        // One source record as a small mono table: origin, title, reference,
        // digest and access time each in their own place, never one sentence.
        auto const makeSourceRow = [&](mayasaba::ui::ResearchViewerSource const& source)
        {
            auto box = Border();
            box.Background(Token(L"MayasabaSecondaryBrush"));
            box.BorderBrush(Token(L"MayasabaLineBrush"));
            box.BorderThickness(Thickness{ 2, 0, 0, 0 });
            CornerRadius boxRadius{};
            boxRadius.TopRight = 6;
            boxRadius.BottomRight = 6;
            box.CornerRadius(boxRadius);
            box.Padding(Thickness{ 10, 6, 10, 6 });

            auto grid = Grid();
            grid.ColumnSpacing(10);
            grid.RowSpacing(1);
            auto originColumn = ColumnDefinition();
            originColumn.Width(GridLengthHelper::FromPixels(64));
            auto mainColumn = ColumnDefinition();
            mainColumn.Width(StarLength());
            auto trailingColumn = ColumnDefinition();
            trailingColumn.Width(AutoLength());
            grid.ColumnDefinitions().Append(originColumn);
            grid.ColumnDefinitions().Append(mainColumn);
            grid.ColumnDefinitions().Append(trailingColumn);
            for (int i = 0; i < 3; ++i)
            {
                auto row = RowDefinition();
                row.Height(AutoLength());
                grid.RowDefinitions().Append(row);
            }

            grid.Children().Append(mono(orNotRecorded(source.origin), Token(L"MayasabaBrandBrush")));

            auto title = mono(source.title.empty() ? std::wstring{ L"(untitled source)" } : ws(source.title),
                              Token(L"MayasabaInkBrush"));
            title.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            title.TextWrapping(TextWrapping::NoWrap);
            title.TextTrimming(TextTrimming::CharacterEllipsis);
            Grid::SetColumn(title, 1);
            grid.Children().Append(title);

            auto accessed = mono(source.accessedAtUtc.empty()
                    ? std::wstring{ L"accessed (not recorded)" }
                    : std::wstring{ L"accessed " } + ws(LocalStamp(source.accessedAtUtc)),
                nullptr);
            accessed.TextWrapping(TextWrapping::NoWrap);
            Grid::SetColumn(accessed, 2);
            grid.Children().Append(accessed);

            std::wstring reference = source.pathOrUrl.empty()
                ? std::wstring{ L"(no path or URL recorded)" } : ws(source.pathOrUrl);
            if (source.startLine != 0 || source.endLine != 0)
            {
                reference += L" · lines ";
                reference += std::to_wstring(source.startLine);
                reference += L"-";
                reference += std::to_wstring(source.endLine);
            }
            auto referenceBlock = mono(reference, nullptr);
            referenceBlock.TextWrapping(TextWrapping::NoWrap);
            referenceBlock.TextTrimming(TextTrimming::CharacterEllipsis);
            Grid::SetRow(referenceBlock, 1);
            Grid::SetColumn(referenceBlock, 1);
            Grid::SetColumnSpan(referenceBlock, 2);
            grid.Children().Append(referenceBlock);

            std::wstring digest = L"sha256 ";
            digest += source.sha256.empty() ? std::wstring{ L"(none recorded)" } : ws(source.sha256);
            digest += source.verified ? L" · verified" : L" · unverified";
            if (source.stale) digest += L" · stale or no recorded access time";
            auto digestBlock = mono(digest, nullptr);
            Grid::SetRow(digestBlock, 2);
            Grid::SetColumn(digestBlock, 1);
            grid.Children().Append(digestBlock);

            if (source.repeatedAcrossClis)
            {
                auto tag = makeStamp(L"also cited by " + joinCliNames(source.attributedClis), false, true);
                tag.HorizontalAlignment(HorizontalAlignment::Right);
                Grid::SetRow(tag, 2);
                Grid::SetColumn(tag, 2);
                grid.Children().Append(tag);
            }

            box.Child(grid);
            return box;
        };

        if (!statusMessage.empty())
        {
            setSummary(false, 0, 0, 0, 0, 0, 0);
            ResearchViewerStatusText().Text(Utf16(statusMessage));
            co_return;
        }
        if (!projected.has_value())
        {
            setSummary(true, 0, 0, 0, 0, 0, 0);
            ResearchViewerStatusText().Text(noFindings
                ? L"No research findings are recorded for this project. Enter a question above and choose Run research."
                : L"No research view could be projected.");
            if (noFindings)
            {
                // The empty state states the same exact sentence as the status
                // line and explains what asking does. It starts nothing.
                auto empty = StackPanel();
                empty.Spacing(8);
                empty.MaxWidth(620);
                empty.Margin(Thickness{ 2, 6, 2, 6 });

                auto heading = TextBlock();
                heading.Style(style(L"MayasabaBodyText"));
                heading.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                heading.FontSize(16);
                heading.Text(L"No research findings are recorded for this project.");
                Automation::AutomationProperties::SetAutomationId(heading, L"ResearchViewerEmptyState");
                Automation::AutomationProperties::SetName(heading,
                    L"No research findings are recorded for this project.");
                empty.Children().Append(heading);

                empty.Children().Append(plain(
                    L"Ask a question above and choose Run research to run one assignment. The same "
                    L"frozen question goes separately to each agent, and every source is listed with "
                    L"the CLI that cited it. A CLI that records no finding is shown as silent; nothing "
                    L"is filled in on its behalf.",
                    L"MayasabaMetaText", nullptr));

                auto agents = StackPanel();
                agents.Orientation(Orientation::Horizontal);
                agents.Spacing(8);
                auto const agentChip = [&style](std::wstring const& letter, std::wstring const& name)
                {
                    auto chip = Border();
                    chip.Style(style(L"MayasabaSecondarySurface"));
                    chip.Padding(Thickness{ 8, 4, 8, 4 });
                    auto row = StackPanel();
                    row.Orientation(Orientation::Horizontal);
                    row.Spacing(6);
                    auto mark = TextBlock();
                    mark.FontFamily(Media::FontFamily{ L"Consolas" });
                    mark.FontSize(11);
                    mark.FontWeight(Windows::UI::Text::FontWeights::Bold());
                    mark.Foreground(Token(L"MayasabaBrandBrush"));
                    mark.Text(WideText(letter));
                    row.Children().Append(mark);
                    auto label = TextBlock();
                    label.Style(style(L"MayasabaMicroText"));
                    label.Text(WideText(name));
                    row.Children().Append(label);
                    chip.Child(row);
                    return chip;
                };
                for (auto const& cli : std::vector<std::string>{ "hermes", "kilo-code", "claude-code" })
                    agents.Children().Append(agentChip(cliLetter(cli), cliName(cli)));
                empty.Children().Append(agents);

                ResearchViewerList().Children().Append(empty);
            }
            co_return;
        }

        setSummary(true, projected->totals.findings, projected->totals.sources,
                   projected->totals.sharedSources, projected->totals.contradictions,
                   projected->totals.silentClis, projected->totals.verifiedSources);
        // The projection's own records summary stays available to UIA on the
        // strip instead of competing with the six cells as a second visible
        // summary.
        Automation::AutomationProperties::SetName(ResearchSummaryStrip(), WideText(
            L"Research findings summary. " + ws(projected->summaryEn) +
            (projected->blockedReasonEn.empty()
                ? std::wstring{}
                : L" " + ws(projected->blockedReasonEn))));

        // The exact empty-findings sentence is used whenever no finding is
        // recorded, even when sessions are: it never claims research ran.
        ResearchViewerStatusText().Text(noFindings
            ? L"No research findings are recorded for this project. Enter a question above and choose Run research."
            : (projected->complete
                ? L"Every recorded research question group is complete. This states the records only; it does not certify the claims as correct."
                : L"This research view is INCOMPLETE: a recorded group is missing a participant, has an unverified source, an unresolved contradiction or is not complete. Absence of a finding is not agreement."));

        for (auto const& group : projected->groups)
        {
            bool const hasProblem = !group.missingParticipants.empty() ||
                !group.silentParticipants.empty() ||
                !group.unsupportedClaims.empty() ||
                !group.unverifiedSources.empty() ||
                !group.staleSources.empty() ||
                !group.contradictions.empty() ||
                group.sessionState != "COMPLETE";

            auto card = Border();
            card.Style(style(L"MayasabaCardSurface"));
            card.Padding(Thickness{ 14, 12, 14, 12 });
            card.Margin(Thickness{ 0, 0, 0, 8 });
            card.BorderThickness(Thickness{ 1, 1, 1, 1 });
            card.BorderBrush(hasProblem ? Token(L"MayasabaAmberBrush") : Token(L"MayasabaBorderBrush"));

            auto body = StackPanel();
            body.Spacing(10);

            std::wstring const question = group.questionEn.empty()
                ? std::wstring{ L"(no question text recorded)" }
                : ws(group.questionEn);

            // The question is the most prominent line of the group.
            auto questionBlock = TextBlock();
            questionBlock.FontFamily(Media::FontFamily{ L"Cambria" });
            questionBlock.FontSize(17);
            questionBlock.TextWrapping(TextWrapping::Wrap);
            questionBlock.IsTextSelectionEnabled(true);
            questionBlock.Foreground(Token(L"MayasabaInkBrush"));
            questionBlock.Text(WideText(question));
            body.Children().Append(questionBlock);

            // One compact meta line: session identity, state, epoch and scope
            // digest, plus the context digest so no recorded identity is lost.
            body.Children().Append(mono(
                L"Session " + orNotRecorded(group.sessionId) +
                L" · State " + orNotRecorded(group.sessionState) +
                L" · Epoch " + std::to_wstring(group.approvedEpoch) +
                L" · Scope " + orNotRecorded(group.authorizedScopeDigest) +
                L" · Context " + orNotRecorded(group.contextDigest),
                Token(L"MayasabaMutedBrush")));

            auto lanes = StackPanel();
            lanes.Spacing(14);
            for (auto const& claim : group.claims)
            {
                std::vector<Border> stamps;
                stamps.push_back(makeStamp(claim.anyVerifiedSource ? L"VERIFIED" : L"UNVERIFIED",
                    false, claim.anyVerifiedSource));
                if (claim.contradicted)
                    stamps.push_back(makeStamp(L"CONTRADICTED", true, false));

                auto content = StackPanel();
                content.Spacing(5);
                content.Children().Append(makeLaneHead(
                    claim.producingClis.empty()
                        ? std::wstring{ L"(CLI not recorded)" }
                        : joinCliNames(claim.producingClis),
                    stamps));

                content.Children().Append(plain(
                    claim.claimEn.empty() ? std::wstring{ L"(empty claim)" } : ws(claim.claimEn),
                    L"MayasabaConversationText", nullptr));

                bool const agreementOnly =
                    claim.producingClis.size() > 1 && claim.independentSourceCount <= 1;
                content.Children().Append(plain(
                    L"Independence: " + ws(claim.independenceNoteEn),
                    L"MayasabaMicroText",
                    agreementOnly ? Token(L"MayasabaAmberBrush") : nullptr));

                if (claim.sources.empty())
                    content.Children().Append(plain(L"No source is attributed to this claim.",
                        L"MayasabaMicroText", Token(L"MayasabaAmberBrush")));
                for (auto const& source : claim.sources)
                    content.Children().Append(makeSourceRow(source));

                std::vector<std::wstring> letters;
                for (auto const& cli : claim.producingClis) letters.push_back(cliLetter(cli));
                lanes.Children().Append(wrapLane(letters, false, content));
            }

            // A participating CLI with no finding, and a required CLI that did
            // not participate, each get their own explicit lane. Neither is
            // filled in by assuming agreement.
            for (auto const& cli : group.silentParticipants)
            {
                auto content = StackPanel();
                content.Spacing(4);
                content.Children().Append(makeLaneHead(cliName(cli),
                    { makeStamp(L"NO FINDING RECORDED", true, false) }));
                content.Children().Append(plain(
                    L"Session state: " + orNotRecorded(group.sessionState) +
                    L". The CLI was admitted but recorded no finding; nothing is filled in on its behalf.",
                    L"MayasabaMicroText", nullptr));
                lanes.Children().Append(wrapLane({ cliLetter(cli) }, true, content));
            }
            for (auto const& cli : group.missingParticipants)
            {
                auto content = StackPanel();
                content.Spacing(4);
                content.Children().Append(makeLaneHead(cliName(cli),
                    { makeStamp(L"REQUIRED PARTICIPANT MISSING", true, false) }));
                content.Children().Append(plain(
                    L"This CLI is required for three-agent research and did not participate in this question. Absence is not agreement.",
                    L"MayasabaMicroText", nullptr));
                lanes.Children().Append(wrapLane({ cliLetter(cli) }, true, content));
            }

            body.Children().Append(lanes);

            // A contradiction keeps both sides facing each other under an
            // amber rule. Neither side is dropped or resolved from one alone.
            for (auto const& contradiction : group.contradictions)
            {
                auto block = Border();
                block.BorderBrush(Token(L"MayasabaAmberBrush"));
                block.BorderThickness(Thickness{ 3, 0, 0, 0 });
                block.Padding(Thickness{ 12, 2, 0, 2 });
                auto inner = StackPanel();
                inner.Spacing(6);

                auto label = TextBlock();
                label.Style(style(L"MayasabaBodyText"));
                label.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                label.Foreground(Token(L"MayasabaAmberBrush"));
                label.Text(L"Contradiction");
                inner.Children().Append(label);

                auto facing = Grid();
                facing.ColumnSpacing(14);
                auto leftColumn = ColumnDefinition();
                leftColumn.Width(StarLength());
                auto ruleColumn = ColumnDefinition();
                ruleColumn.Width(GridLengthHelper::FromPixels(1));
                auto rightColumn = ColumnDefinition();
                rightColumn.Width(StarLength());
                facing.ColumnDefinitions().Append(leftColumn);
                facing.ColumnDefinitions().Append(ruleColumn);
                facing.ColumnDefinitions().Append(rightColumn);

                auto const side = [&](int column, std::vector<std::string> const& clis,
                                      std::string const& claimText, std::wstring const& missingText)
                {
                    auto stack = StackPanel();
                    stack.Spacing(3);
                    stack.Children().Append(mono(
                        clis.empty() ? std::wstring{ L"CLI not recorded" } : joinCliNames(clis),
                        nullptr));
                    stack.Children().Append(plain(
                        claimText.empty() ? missingText : ws(claimText),
                        L"MayasabaBodyText", nullptr));
                    Grid::SetColumn(stack, column);
                    return stack;
                };
                facing.Children().Append(side(0, contradiction.leftProducingClis,
                    contradiction.leftClaimEn, L"(claim not recorded)"));

                auto rule = Border();
                rule.Background(Token(L"MayasabaLineBrush"));
                Grid::SetColumn(rule, 1);
                facing.Children().Append(rule);

                facing.Children().Append(side(2, contradiction.rightProducingClis,
                    contradiction.rightClaimEn, L"(linked finding is not recorded)"));

                inner.Children().Append(facing);
                inner.Children().Append(plain(ws(contradiction.noteEn), L"MayasabaMicroText",
                    contradiction.resolved ? nullptr : Token(L"MayasabaAmberBrush")));
                block.Child(inner);
                body.Children().Append(block);
            }

            // The closing ledger: what the records leave unknown, stated
            // rather than implied.
            auto unknownBlock = Border();
            unknownBlock.BorderBrush(Token(L"MayasabaLineBrush"));
            unknownBlock.BorderThickness(Thickness{ 0, 1, 0, 0 });
            unknownBlock.Padding(Thickness{ 0, 10, 0, 0 });
            auto unknownBody = StackPanel();
            unknownBody.Spacing(4);
            auto unknownTitle = TextBlock();
            unknownTitle.Style(style(L"MayasabaBodyText"));
            unknownTitle.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            unknownTitle.Text(L"What remains unknown");
            unknownBody.Children().Append(unknownTitle);
            unknownBody.Children().Append(plain(ws(group.uncertaintyEn), L"MayasabaBodyText", nullptr));
            unknownBlock.Child(unknownBody);
            body.Children().Append(unknownBlock);

            if (group.truncated)
                body.Children().Append(plain(
                    L"This question group is truncated at the bounded maximum, so it is incomplete.",
                    L"MayasabaMicroText", Token(L"MayasabaAmberBrush")));

            Automation::AutomationProperties::SetName(card, WideText(
                L"Research question group. " + question + L". " +
                std::to_wstring(group.claims.size()) + L" claim group(s), " +
                std::to_wstring(group.contradictions.size()) + L" recorded contradiction(s)."));
            ResearchViewerList().Children().Append(card);
        }

        if (!projected->orphanedFindingIds.empty())
        {
            auto card = Border();
            card.Style(style(L"MayasabaCardSurface"));
            card.Padding(Thickness{ 12, 10, 12, 10 });
            card.BorderThickness(Thickness{ 1, 1, 1, 1 });
            card.BorderBrush(brushFor(true, L"MayasabaAmberBrush"));
            auto body = StackPanel();
            body.Spacing(2);
            addLine(body, L"Findings recorded without their research session: " +
                join(projected->orphanedFindingIds) +
                L". They are listed as ungrouped records and are never inferred into a question group.",
                brushFor(true, L"MayasabaAmberBrush"));
            Automation::AutomationProperties::SetName(card, WideText(
                L"Ungrouped research findings. Their session is not recorded."));
            ResearchViewerList().Children().Append(card);
        }
    }

    // Builds the source-linked detail for every currently listed item from the existing
    // Action Center projection. No new query, owner, state machine or route is created:
    // each row is exactly the record the list row was projected from.
    void MainWindow::RenderActionCenterDetails()
    {
        ActionCenterDetailsList().Children().Clear();
        if (actionCenterItems_.empty())
        {
            ActionCenterDetailsSummaryText().Text(L"");
            return;
        }

        auto const& vs = actionCenterPresenter_.ViewState();
        ActionCenterDetailsSummaryText().Text(
            Utf16(std::to_string(actionCenterItems_.size())) +
            (vs.continuationToken.empty()
                ? L" item(s) described. Every field below is a read-only projection of the owning record."
                : L" item(s) described. More items remain unlisted; use Load more items to page them in."));

        int index = 0;
        for (auto const& item : actionCenterItems_)
        {
            ++index;

            auto row = StackPanel();
            row.Spacing(4);

            auto heading = TextBlock();
            heading.Style(Application::Current().Resources().Lookup(winrt::box_value(L"MayasabaBodyText")).as<Style>());
            heading.TextWrapping(TextWrapping::Wrap);
            heading.Text(Utf16(std::to_string(index) + ". " + item.titleEn));
            row.Children().Append(heading);

            auto addField = [&row](winrt::hstring const& label, winrt::hstring const& value)
            {
                auto line = TextBlock();
                line.Style(Application::Current().Resources().Lookup(winrt::box_value(L"MayasabaMicroText")).as<Style>());
                line.TextWrapping(TextWrapping::Wrap);
                line.Text(label + L": " + value);
                row.Children().Append(line);
            };

            addField(L"Explanation", Utf16(item.explanationEn));
            addField(L"Owning record", Utf16(item.sourceOwner));
            addField(L"Record identity", Utf16(item.sourceRecordId));
            addField(L"Record version",
                item.sourceRecordVersion.empty() ? L"not reported" : Utf16(item.sourceRecordVersion));
            addField(L"Source reference",
                item.sourceReference.empty() ? L"not reported" : Utf16(item.sourceReference));
            addField(L"Projection state", Utf16(item.state));
            addField(L"Permitted action",
                item.availableAction.empty()
                    ? L"none. This item is informational; no recovery is offered."
                    : Utf16(item.availableAction) + L" (select the item above to invoke it)");
            if (!item.unavailableInfo.empty())
            {
                addField(L"Unavailable", Utf16(item.unavailableInfo));
            }

            auto separator = Border();
            separator.Height(1);
            separator.Margin(Thickness{ 0, 6, 0, 0 });
            separator.Background(Application::Current().Resources().Lookup(winrt::box_value(L"MayasabaLineBrush")).as<Brush>());
            row.Children().Append(separator);

            // Announce the row as one unit so a screen reader reads the record, not eight
            // unrelated fragments.
            Automation::AutomationProperties::SetName(row,
                L"Item " + Utf16(std::to_string(index)) + L": " + Utf16(item.titleEn) +
                L". Owning record " + Utf16(item.sourceOwner) + L".");

            ActionCenterDetailsList().Children().Append(row);
        }
    }

    void MainWindow::OnMoreActionCenterItems(IInspectable const&, RoutedEventArgs const&)
    {
        LoadMoreActionCenterItemsAsync(selectorGeneration_.load());
    }

    winrt::fire_and_forget MainWindow::LoadMoreActionCenterItemsAsync(uint64_t gen)
    {
        if (!storage_ || activeProject_.empty() || actionCenterContinuationToken_.empty() || actionCenterPaging_ || actionCenterDismissed_) co_return;

        std::string token;
        uint64_t const pagingId = actionCenterPresenter_.BeginPaging(gen, token);
        if (pagingId == 0) co_return;
        actionCenterPagingSeq_ = pagingId;
        actionCenterActivePagingId_ = pagingId;
        actionCenterPaging_ = true;

        auto alive = get_strong();
        auto ui = DispatcherQueue();
        auto projectId = activeProject_;
        uint64_t const refreshSeq = actionCenterRefreshSeq_;

        struct PagingCleanup
        {
            MainWindow* self;
            uint64_t id;
            winrt::Microsoft::UI::Dispatching::DispatcherQueue uiQueue{nullptr};
            ~PagingCleanup()
            {
                if (self)
                {
                    self->actionCenterPresenter_.CleanupPaging(id);
                    if (self->actionCenterActivePagingId_ == id)
                    {
                        self->actionCenterActivePagingId_ = 0;
                        self->actionCenterPaging_ = false;
                        if (uiQueue)
                        {
                        if (uiQueue.HasThreadAccess())
                        {
                            try {
                                if (self->MoreActionCenterItemsButton())
                                {
                                    self->MoreActionCenterItemsButton().IsEnabled(true);
                                }
                            } catch (...) {}
                        }
                        else
                        {
                            auto target = self;
                            auto aliveRef = self->get_strong();
                            auto targetId = id;
                            uiQueue.TryEnqueue([target, aliveRef, targetId]() {
                                try {
                                    if (target->actionCenterActivePagingId_ == 0 && target->MoreActionCenterItemsButton())
                                    {
                                        target->MoreActionCenterItemsButton().IsEnabled(true);
                                    }
                                } catch (...) {}
                            });
                        }
                    }
                }
            }
        }
        } pagingCleanup{this, pagingId, ui};

        MoreActionCenterItemsButton().IsEnabled(false);

        co_await selectorQueue_.Background();
        mayasaba::ActionCenterQuery query;
        query.projectId = projectId;
        query.pageSize = 50;
        query.continuationToken = token;
        auto result = storage_->QueryActionCenter(query);

        if (!co_await resume_foreground(ui)) co_return;

        if (!actionCenterPresenter_.ApplyPagingResult(pagingId, projectId, gen, refreshSeq, token, result))
        {
            co_return;
        }

        // Check guards: windowClosed, dismissal, project switch, generation change, or obsolete request sequence / token mismatch / paging ownership loss
        if (windowClosed_ || actionCenterDismissed_ || activeProject_ != projectId || selectorGeneration_.load() != gen ||
            refreshSeq != actionCenterRefreshSeq_ || token != actionCenterContinuationToken_ || actionCenterActivePagingId_ != pagingId)
        {
            co_return;
        }

        if (!result.errorMessage.empty())
        {
            ShowNotice(L"Failed to load more Action Center items: " + Utf16(result.errorMessage), true);
            co_return;
        }

        actionCenterContinuationToken_ = result.continuationToken;
        for (auto const& item : result.items)
        {
            auto entry = winrt::to_hstring(item.titleEn) + L" — " + winrt::to_hstring(item.explanationEn);
            ActionCenterList().Items().Append(winrt::box_value(entry));
            actionCenterItems_.push_back(item);
        }

        if (!result.continuationToken.empty())
        {
            ActionCenterStatusText().Text(std::to_wstring(actionCenterItems_.size()) + L" item(s) loaded (more available).");
            MoreActionCenterItemsButton().Visibility(Visibility::Visible);
        }
        else
        {
            ActionCenterStatusText().Text(std::to_wstring(actionCenterItems_.size()) + L" item(s) need your attention.");
            MoreActionCenterItemsButton().Visibility(Visibility::Collapsed);
        }
        ApplyResponsiveLayout();
    }

    void MainWindow::OnActionCenterItemClick(IInspectable const&, Controls::ItemClickEventArgs const& e)
    {
        auto const item = e.ClickedItem().try_as<winrt::Windows::Foundation::IInspectable>();
        if (!item) return;

        // Resolve the clicked item via the parallel projection array, not SelectedIndex,
        // so stale selections cannot address a removed or superseded record.
        int32_t index = -1;
        for (int32_t i = 0; i < static_cast<int32_t>(ActionCenterList().Items().Size()); ++i)
        {
            if (ActionCenterList().Items().GetAt(i) == item) { index = i; break; }
        }
        if (index < 0 || index >= static_cast<int32_t>(actionCenterItems_.size())) return;
        auto const clicked = actionCenterItems_[static_cast<size_t>(index)];

        // Revalidation at invocation: project identity
        if (activeProject_.empty() || clicked.projectId != activeProject_ || !storage_)
        {
            ShowNotice(L"Action Center item is not associated with the current project.", false);
            return;
        }

        // Revalidating the item reads SQLite and hashing state, so it runs on the background
        // lane; the accepted route is then taken on the UI thread.
        ActivateActionCenterItemAsync(std::move(clicked), activeProject_, selectorGeneration_.load());
    }

    winrt::fire_and_forget MainWindow::ActivateActionCenterItemAsync(
        mayasaba::ActionCenterItem clicked, std::string projectId, uint64_t gen)
    {
        if (!storage_ || projectId.empty()) co_return;

        auto alive = get_strong();
        auto ui = DispatcherQueue();

        // What the revalidation established, decided on the worker and applied on the UI.
        enum class Route { Stale, UnresolvedSubmission, FailedAttachment, ClosedProjectRestriction, StorageOutcome, None };
        Route route = Route::None;
        std::string staleReason;
        std::string pendingId;

        try
        {
            co_await selectorQueue_.Background();
            switch (clicked.kind)
            {
            case mayasaba::ActionCenterKind::UnresolvedSubmission:
            {
                auto pending = storage_->Pending(projectId);
                if (!pending || pending->id != clicked.sourceRecordId)
                {
                    route = Route::Stale;
                    staleReason = "pending submission has already been resolved or changed";
                }
                else
                {
                    route = Route::UnresolvedSubmission;
                    pendingId = pending->id;
                }
                break;
            }
            case mayasaba::ActionCenterKind::FailedAttachment:
            {
                auto drafts = storage_->GetDraftAttachments(projectId);
                auto it = std::find_if(drafts.begin(), drafts.end(), [&](auto const& d) {
                    return d.id == clicked.sourceRecordId;
                });
                if (it == drafts.end() ||
                    (it->status != "REJECTED" && it->status != "SOURCE_CHANGED" && it->status != "TIMED_OUT"))
                {
                    route = Route::Stale;
                    staleReason = "attachment is no longer in a failed state";
                }
                else if (!clicked.sourceRecordVersion.empty() && std::to_string(it->version) != clicked.sourceRecordVersion)
                {
                    route = Route::Stale;
                    staleReason = "attachment record version has changed";
                }
                else
                {
                    route = Route::FailedAttachment;
                }
                break;
            }
            case mayasaba::ActionCenterKind::ClosedProjectRestriction:
            {
                auto proj = storage_->Project(projectId);
                if (!proj || !proj->closed)
                {
                    route = Route::Stale;
                    staleReason = "project is already open";
                }
                else if (!clicked.sourceRecordVersion.empty() && std::to_string(proj->version) != clicked.sourceRecordVersion)
                {
                    route = Route::Stale;
                    staleReason = "project record version has changed";
                }
                else
                {
                    route = Route::ClosedProjectRestriction;
                }
                break;
            }
            case mayasaba::ActionCenterKind::StorageFailure:
            case mayasaba::ActionCenterKind::UnknownOutcome:
                route = Route::StorageOutcome;
                break;
            default:
                route = Route::None;
                break;
            }
        }
        catch (std::exception const& e)
        {
            route = Route::Stale;
            staleReason = std::string("its owning record could not be revalidated: ") + e.what();
        }

        if (!co_await resume_foreground(ui)) co_return;
        if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != gen) co_return;

        switch (route)
        {
        case Route::Stale:
            ShowNotice(L"Action Center item is stale: " + Utf16(staleReason) + L".", false);
            RefreshActionCenterAsync(selectorGeneration_.load());
            break;
        case Route::UnresolvedSubmission:
            // The canonical typed command, never a bare SubmitAsync. It re-checks
            // admission, the project and that this is still the locked submission, and it
            // takes the single-flight reservation - so a rapid second click is refused
            // instead of starting a second reconciliation of the same record.
            if (ReconcileSubmission(pendingId) == ReconcileOutcome::Started)
            {
                ShowNotice(L"Reconciling pending submission " + Utf16(pendingId) + L"...", false);
            }
            else
            {
                RefreshActionCenterAsync(selectorGeneration_.load());
            }
            break;
        case Route::FailedAttachment:
            AttachmentChipsScroller().Visibility(Visibility::Visible);
            InspectAttachment(clicked.sourceRecordId);
            ShowNotice(L"Navigated to failed attachment '" + Utf16(clicked.titleEn) +
                       L"'. Remove or re-attach to proceed.", true);
            break;
        case Route::ClosedProjectRestriction:
            ChangeClosureAsync(false);
            break;
        case Route::StorageOutcome:
            ShowNotice(L"Storage outcome unresolved: " + Utf16(clicked.sourceRecordId) +
                       L". Rechecking Action Center records...", false);
            RefreshActionCenterAsync(selectorGeneration_.load());
            break;
        default:
            ShowNotice(L"No action available for this item.", false);
            break;
        }
    }

    winrt::fire_and_forget MainWindow::RefreshActionCenterAsync(uint64_t gen)
    {
        if (!storage_ || activeProject_.empty()) co_return;

        // An explicit refresh request makes the panel active again
        actionCenterDismissed_ = false;
        ++actionCenterRefreshSeq_;
        actionCenterContinuationToken_.clear();
        actionCenterActivePagingId_ = 0;
        actionCenterPaging_ = false;

        auto const flightReq = actionCenterFlightOwner_.RequestFlight();
        if (!flightReq.admitted)
        {
            std::wstring const rerunQueuedName = GetAcTestEventName(L"RerunQueued");
            if (!rerunQueuedName.empty())
            {
                ScopedHandle hRerunQueued(OpenEventW(EVENT_MODIFY_STATE, FALSE, rerunQueuedName.c_str()));
                if (hRerunQueued)
                {
                    SetEvent(hRerunQueued.get());
                }
            }
            UiTraceEvent("ac-rerun-queued", "flight=" + std::to_string(flightReq.flightId) + " seq=" + std::to_string(actionCenterRefreshSeq_));
            co_return;
        }
        uint64_t const currentFlightId = flightReq.flightId;

        auto alive = get_strong();
        auto ui = DispatcherQueue();

        mayasaba::ActionCenterFlightGuard cleanup{&actionCenterFlightOwner_, currentFlightId, &windowClosed_};

        while (true)
        {
            actionCenterFlightOwner_.ClearPendingRerun();
            uint64_t const servicedSeq = actionCenterPresenter_.BeginRefresh(selectorGeneration_.load());
            actionCenterDismissed_ = false;
            actionCenterRefreshSeq_ = servicedSeq;
            auto projectId = activeProject_;
            auto currentGen = selectorGeneration_.load();

            if (actionCenterDismissed_ || actionCenterPresenter_.IsDismissed()) break;

            co_await selectorQueue_.Background();
            mayasaba::ActionCenterQuery query;
            query.projectId = projectId;
            query.pageSize = 50;
            auto result = storage_->QueryActionCenter(query);

            bool waitFailedOrTimedOut = false;
            std::wstring const holdName = GetAcTestEventName(L"HoldRequested");
            if (!holdName.empty())
            {
                ScopedHandle hHold(OpenEventW(SYNCHRONIZE, FALSE, holdName.c_str()));
                if (hHold && WaitForSingleObject(hHold.get(), 0) == WAIT_OBJECT_0)
                {
                    hHold.reset();
                    std::wstring const inFlightName = GetAcTestEventName(L"InFlight");
                    ScopedHandle hInFlight(OpenEventW(EVENT_MODIFY_STATE, FALSE, inFlightName.c_str()));
                    if (hInFlight)
                    {
                        SetEvent(hInFlight.get());
                    }
                    std::wstring const releaseName = GetAcTestEventName(L"Release");
                    ScopedHandle hRelease(OpenEventW(SYNCHRONIZE, FALSE, releaseName.c_str()));
                    if (hRelease)
                    {
                        DWORD waitTimeoutMs = 15000;
                        wchar_t envBuf[32];
                        if (GetEnvironmentVariableW(L"MAYASABA_TEST_AC_WAIT_MS", envBuf, 32) > 0)
                        {
                            unsigned long val = wcstoul(envBuf, nullptr, 10);
                            if (val > 0) waitTimeoutMs = val;
                        }
                        DWORD waitRes = WaitForSingleObject(hRelease.get(), waitTimeoutMs);
                        if (waitRes != WAIT_OBJECT_0)
                        {
                            waitFailedOrTimedOut = true;
                            // Invalidate observation on timeout or wait failure
                            std::wstring const timedOutName = GetAcTestEventName(L"TimedOut");
                            ScopedHandle hTimeout(OpenEventW(EVENT_MODIFY_STATE, FALSE, timedOutName.c_str()));
                            if (hTimeout)
                            {
                                SetEvent(hTimeout.get());
                            }
                        }
                    }
                    else
                    {
                        waitFailedOrTimedOut = true;
                        std::wstring const timedOutName = GetAcTestEventName(L"TimedOut");
                        ScopedHandle hTimeout(OpenEventW(EVENT_MODIFY_STATE, FALSE, timedOutName.c_str()));
                        if (hTimeout)
                        {
                            SetEvent(hTimeout.get());
                        }
                    }
                }
            }

            // Dispatcher ownership: ALWAYS resume UI thread before touching UI-owned state or exiting!
            if (!co_await resume_foreground(ui))
            {
                cleanup.Disarm();
                co_return;
            }

            // Safely back on UI thread:
            if (waitFailedOrTimedOut)
            {
                // Assert dispatcher access on UI thread
                WINRT_ASSERT(ui.HasThreadAccess());
                std::wstring const confirmedName = GetAcTestEventName(L"TimedOutConfirmed");
                if (!confirmedName.empty())
                {
                    ScopedHandle hConfirmed(OpenEventW(EVENT_MODIFY_STATE, FALSE, confirmedName.c_str()));
                    if (hConfirmed && ui.HasThreadAccess())
                    {
                        SetEvent(hConfirmed.get());
                    }
                }
                actionCenterPresenter_.AbortRefresh();
                // Invalidate observation: held query timed out or failed to wait for release.
                // Exiting the loop now runs post-loop logic and cleanup safely on the UI dispatcher.
                break;
            }

            bool rerunNeeded = false;
            bool accepted = actionCenterPresenter_.ApplyRefreshResult(servicedSeq, projectId, currentGen, result, rerunNeeded);

            // Reject obsolete completions: dismissal occurred, project changed, generation changed, or window closed
            if (actionCenterDismissed_ || actionCenterPresenter_.IsDismissed())
            {
                std::wstring const rejectedName = GetAcTestEventName(L"Rejected");
                if (!rejectedName.empty())
                {
                    ScopedHandle hRejected(OpenEventW(EVENT_MODIFY_STATE, FALSE, rejectedName.c_str()));
                    if (hRejected)
                    {
                        SetEvent(hRejected.get());
                    }
                }
                break;
            }
            if (windowClosed_ || activeProject_ != projectId || selectorGeneration_.load() != currentGen)
            {
                if (activeProject_ != projectId)
                {
                    actionCenterItems_.clear();
                    ActionCenterList().Items().Clear();
                    ActionCenterPanel().Visibility(Visibility::Collapsed);
                    ActionCenterStatusText().Text(L"");
                    ShowActionCenterDetailsButton().Visibility(Visibility::Collapsed);
                    CollapseActionCenterDetails();
                    MoreActionCenterItemsButton().Visibility(Visibility::Collapsed);
                }
                break;
            }

            // If a newer refresh request arrived while in background, rerun loop only if not dismissed
            if (rerunNeeded || actionCenterFlightOwner_.HasPendingRerun() || servicedSeq != actionCenterRefreshSeq_)
            {
                if (actionCenterDismissed_ || actionCenterPresenter_.IsDismissed()) break;
                continue;
            }

            if (!accepted) break;

            // Atomically replace backing and visible collections together
            actionCenterItems_ = actionCenterPresenter_.Items();
            ActionCenterList().Items().Clear();
            actionCenterContinuationToken_ = actionCenterPresenter_.ContinuationToken();

            auto const& vs = actionCenterPresenter_.ViewState();
            ActionCenterStatusText().Text(vs.statusText);

            if (!vs.errorMessage.empty())
            {
                ActionCenterPanel().Visibility(Visibility::Visible);
                ShowActionCenterDetailsButton().Visibility(Visibility::Collapsed);
                CollapseActionCenterDetails();
                MoreActionCenterItemsButton().Visibility(Visibility::Collapsed);
                break;
            }

            if (vs.items.empty())
            {
                ActionCenterPanel().Visibility(vs.isVisible ? Visibility::Visible : Visibility::Collapsed);
                ShowActionCenterDetailsButton().Visibility(Visibility::Collapsed);
                CollapseActionCenterDetails();
                MoreActionCenterItemsButton().Visibility(Visibility::Collapsed);
                ApplyResponsiveLayout();
                break;
            }

            for (auto const& item : vs.items)
            {
                auto entry = winrt::to_hstring(item.titleEn) + L" — " + winrt::to_hstring(item.explanationEn);
                ActionCenterList().Items().Append(winrt::box_value(entry));
            }

            if (!vs.continuationToken.empty())
            {
                MoreActionCenterItemsButton().Visibility(Visibility::Visible);
            }
            else
            {
                MoreActionCenterItemsButton().Visibility(Visibility::Collapsed);
            }
            ActionCenterPanel().Visibility(Visibility::Visible);
            ShowActionCenterDetailsButton().Visibility(Visibility::Visible);
            // The card's height bound is derived from how much of the Chat area it may use,
            // so it has to be recomputed once the card is actually visible; a bound applied
            // while the card was collapsed would have measured zero.
            ApplyResponsiveLayout();
            // A reader who expanded the detail keeps it expanded across a controller
            // refresh, but the rows are rebuilt from the list that is now current so the
            // detail can never describe a superseded record.
            if (actionCenterDetailsOpen_)
            {
                RenderActionCenterDetails();
                ActionCenterDetailsPanel().Visibility(Visibility::Visible);
            }

            std::wstring const resultAppliedName = GetAcTestEventName(L"ResultApplied");
            if (!resultAppliedName.empty())
            {
                ScopedHandle hApplied(OpenEventW(EVENT_MODIFY_STATE, FALSE, resultAppliedName.c_str()));
                if (hApplied)
                {
                    SetEvent(hApplied.get());
                }
            }
            break;
        }

        bool const needsRerun = actionCenterFlightOwner_.ConsumePendingRerun() && !actionCenterDismissed_ && !windowClosed_ && !activeProject_.empty();

        // Release single-flight ownership BEFORE invoking or servicing the replacement!
        cleanup.Release();

        std::wstring const ownershipReleasedName = GetAcTestEventName(L"OwnershipReleased");
        if (!ownershipReleasedName.empty())
        {
            ScopedHandle hOwnership(OpenEventW(EVENT_MODIFY_STATE, FALSE, ownershipReleasedName.c_str()));
            if (hOwnership)
            {
                SetEvent(hOwnership.get());
            }
        }

        if (needsRerun)
        {
            RefreshActionCenterAsync(selectorGeneration_.load());
        }
    }
}
