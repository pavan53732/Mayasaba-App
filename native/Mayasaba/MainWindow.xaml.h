#pragma once
#include "MainWindow.g.h"
#include "Storage.h"
#include "SerialQueue.h"
#include "ProjectService.h"
#include "AttachmentService.h"
#include "AttachmentIngestionCoordinator.h"
#include "AttachmentAdmission.h"
#include "ProjectRoot.h"
#include "Motion.h"
#include "Timeline.h"
#include "SearchController.h"
#include "CommandPalette.h"
#include "ActionCenterPresenter.h"
#include "NativeDiffProjection.h"
#include "AgentGateway.h"
#include "TurnOrchestrator.h"
#include "WorkflowCoordinator.h"
#include "TimelineScrollPolicy.h"
#include "UiTraceBudget.h"
#include <array>
#include <atomic>
#include <fstream>
#include <memory>
#include <string>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>

// UXE-05. Only the projection view crosses into the window header; the
// projection itself is included by the implementation file.
namespace mayasaba::ui { struct CouncilComparisonView; }

namespace winrt::Mayasaba::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();
        ~MainWindow();
        void OnWelcomeNext(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnWelcomeBack(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnWelcomeKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void OnChooseFolder(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnSwitchProject(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnDraftChanged(IInspectable const&, Microsoft::UI::Xaml::Controls::TextChangedEventArgs const&);
        void OnComposerKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        // Per-Windows-user composer keyboard mode. The preference never submits
        // the draft when it changes, and its active mode is always announced.
        void OnToggleComposerKeyboardMode(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void LoadComposerKeyboardMode();
        void SaveComposerKeyboardMode();
        void ApplyComposerKeyboardMode();
        void OnSend(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnAttachFiles(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnComposerDragOver(IInspectable const&, Microsoft::UI::Xaml::DragEventArgs const&);
        winrt::fire_and_forget OnComposerDrop(IInspectable const&, Microsoft::UI::Xaml::DragEventArgs const&);
        void OnStart(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnPause(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnResume(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnStop(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCloseProject(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnReopen(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnDiagnostics(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // UXE-12 project evidence export. A contextual action from the header's
        // more-actions menu, not a route: it asks for a destination folder with the
        // native picker, loads the project's owner records on the serial store lane,
        // assembles the bundle there and writes it without replacing an existing file.
        void OnExportProjectEvidence(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        winrt::fire_and_forget ExportProjectEvidenceAsync(std::string projectId, uint64_t gen);
        void OnExit(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnFolderKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void OnToggleCreateFolder(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnBrowseParentFolder(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnNewFolderNameChanged(IInspectable const&, Microsoft::UI::Xaml::Controls::TextChangedEventArgs const&);
        void OnCreateAndOpenFolder(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCancelCreateFolder(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCancelDraftCollision(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnKeepTargetDraft(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnUsePrebindDraft(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCancelSwitch(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnRecentPrevious(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnRecentNext(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnRetryStore(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnRecentFilterTextChanged(IInspectable const&, Microsoft::UI::Xaml::Controls::TextChangedEventArgs const&);
        void OnClearRecentFilter(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnRecentStatusFilterChanged(IInspectable const&, Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
        void OnRecentFilterBoxKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void OnChatKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void OnSearchMessagesClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnSearchQueryChanged(IInspectable const&, Microsoft::UI::Xaml::Controls::TextChangedEventArgs const&);
        void OnClearSearchQuery(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCloseSearch(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // Command palette (UXE-11). It lists the native commands and invokes the
        // SAME handlers as their visible controls; it is not a second authority.
        void OnCommandPaletteQueryChanged(IInspectable const&, Microsoft::UI::Xaml::Controls::TextChangedEventArgs const&);
        void OnCommandPaletteKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void OnCommandPaletteItemClick(IInspectable const&, Microsoft::UI::Xaml::Controls::ItemClickEventArgs const&);
        void OnCloseCommandPalette(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OpenCommandPalette();
        void CloseCommandPalette();
        void RefreshCommandPalette();
        void InvokePaletteCommand(mayasaba::ui::CommandId id);
        void OnCloseActionCenter(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnShowActionCenterDetails(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCloseActionCenterDetails(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // Shared close path for the Close button and Escape.
        void CloseActionCenterDetails();
        // Builds the source-linked detail rows for the currently listed items from the
        // existing Action Center projection. Presentation only: it issues no query.
        void RenderActionCenterDetails();
        // Collapses and forgets the detail. Used wherever the list itself is cleared or
        // superseded, so the detail can never describe records that are no longer listed.
        void CollapseActionCenterDetails();
        void OnMoreActionCenterItems(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnActionCenterItemClick(IInspectable const&, Microsoft::UI::Xaml::Controls::ItemClickEventArgs const&);
        // Council comparison (UXE-05). A temporary sheet over Chat reached from the
        // header's more-actions menu. Its rows are a read-only projection of the
        // latest recorded Council Engine round; opening it binds nothing.
        void OnShowCouncilComparison(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCloseCouncilComparison(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // Shared close path for the Close button and Escape.
        void CloseCouncilComparison();
        // Collapses and forgets the sheet, and supersedes any load still running.
        // Used wherever the bound project changes, so it can never describe records
        // that belong to another project.
        void CollapseCouncilComparison();
        // Builds the sectioned rows from the projection's read-only view.
        void RenderCouncilComparison(mayasaba::ui::CouncilComparisonView const& view);
        // Resolves the latest decision point and round off the UI thread on the
        // serial store lane, projects there, and paints only on the UI thread.
        // A generation counter discards a superseded completion.
        winrt::fire_and_forget LoadCouncilComparisonAsync(std::string projectId, uint64_t gen);
        // Diff inspector (UXE-03). A temporary read-only sheet over Chat reached
        // from the header's more-actions menu. It shows the exact baseline and
        // proposed content DiffContentStore retained for the bound project's
        // publications, digest-verified on every read. It never substitutes the
        // current workspace file, and it authorizes, publishes and reverts nothing.
        void OnShowDiffInspector(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCloseDiffInspector(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // Shared close path for the Close button, the search box and Escape.
        void CloseDiffInspector();
        // Collapses and forgets the sheet, superseding any load still running.
        // Used wherever the bound project changes, so it can never describe
        // publications that belong to another project.
        void CollapseDiffInspector();
        // Loads the retained publication content on the serial store lane,
        // verifies and projects it there, and paints only on the UI thread. A
        // generation counter discards a superseded completion.
        winrt::fire_and_forget LoadDiffInspectorAsync(std::string projectId, uint64_t gen);
        // Evidence timeline (UXE-07). A temporary read-only sheet over Chat reached
        // from the header's more-actions menu. It projects one subject's recorded
        // progression from authoritative owner records; it narrates nothing and
        // binds nothing.
        void OnShowEvidenceTimeline(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCloseEvidenceTimeline(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // Shared close path for the Close button and Escape.
        void CloseEvidenceTimeline();
        // Collapses and forgets the sheet, superseding any load still running.
        // Used wherever the bound project changes, so it can never describe
        // records that belong to another project.
        void CollapseEvidenceTimeline();
        // Loads the subject's owner records on the serial store lane, projects
        // there, and paints only on the UI thread. A generation counter discards
        // a superseded completion.
        winrt::fire_and_forget LoadEvidenceTimelineAsync(std::string projectId, uint64_t gen);
        // Recovery inspector (UXE-10). A temporary read-only sheet over Chat reached
        // from the header's more-actions menu. It lists recovery obligations from
        // owner records and offers only the next action an owning record permits.
        void OnShowRecoveryInspector(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCloseRecoveryInspector(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // Shared close path for the Close button and Escape.
        void CloseRecoveryInspector();
        // Collapses and forgets the sheet, superseding any load still running.
        void CollapseRecoveryInspector();
        // Loads the recovery-affecting records on the serial store lane, projects
        // there, and paints only on the UI thread. A generation counter discards a
        // superseded completion.
        winrt::fire_and_forget LoadRecoveryInspectorAsync(std::string projectId, uint64_t gen);
        // Research viewer (UXE-08). A temporary sheet over Chat reached from the
        // header's more-actions menu. It arranges recorded research sessions,
        // findings and attributed sources, and its request entry asks the
        // controller to conduct one explicit research run; UI code opens no
        // network path of its own.
        void OnShowResearchViewer(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnCloseResearchViewer(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // Shared close path for the Close button and Escape.
        void CloseResearchViewer();
        // Collapses and forgets the sheet, superseding any load still running.
        // Used wherever the bound project changes, so it can never describe
        // records that belong to another project.
        void CollapseResearchViewer();
        // Loads the bound project's research records on the serial store lane,
        // projects there, and paints only on the UI thread. A generation counter
        // discards a superseded completion.
        winrt::fire_and_forget LoadResearchViewerAsync(std::string projectId, uint64_t gen);
        void OnSearchDiffTextChanged(IInspectable const&,
                                     Microsoft::UI::Xaml::Controls::TextChangedEventArgs const&);
        void OnSearchDiffKeyDown(IInspectable const&,
                                 Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void OnDiffSearchNext(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        void OnDiffSearchPrevious(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // An elided unchanged run asks for its full lines again. The verified
        // content is already in memory, so this re-projects it with more context
        // and never reads storage.
        void ExpandDiffFile(std::size_t fileIndex);
        void RenderDiffInspector();
        // Recomputes FindInDiff matches for the current query over the loaded
        // views. `selectFirst` moves to the first match when there is one.
        void RefreshDiffMatches(bool selectFirst);
        void NavigateDiffMatch(int step);
        void HighlightCurrentDiffMatch();
        void ClearDiffMatchHighlight();
        void UpdateDiffMatchCount();
        // Revalidates the selected item against its owning record before routing it, then
        // routes on the UI thread. The revalidation reads SQLite, so it must not run on the
        // UI thread; the routing itself must, because it drives existing UI entry points.
        winrt::fire_and_forget ActivateActionCenterItemAsync(
            mayasaba::ActionCenterItem clicked, std::string projectId, uint64_t gen);
        void OnCloseAttachmentPreview(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        winrt::fire_and_forget RefreshActionCenterAsync(uint64_t gen);
        // CLI readiness. `RefreshReadinessAsync` runs discovery, the D-11 selection
        // rule and the bounded probe off the UI thread, then repaints the projection.
        // `RecheckCli` is the **Recheck** action; `LocateCli` is **Locate executable**
        // (and **Choose executable** when a tie must be broken). Neither gates any
        // user surface.
        winrt::fire_and_forget RefreshReadinessAsync();
        winrt::fire_and_forget RecheckCli(int cliIndex);
        winrt::fire_and_forget LocateCli(int cliIndex);
        winrt::fire_and_forget SelectCliCandidate(int cliIndex, std::wstring canonicalPath);
        winrt::Windows::Foundation::IAsyncAction PersistCliPinAfterDetectionAsync(int cliIndex);
        // One bounded detection pass, runnable on the background lane and awaited by
        // the three entry points above. A fire_and_forget coroutine is not itself
        // awaitable, so the shared work lives in a real async operation.
        winrt::Windows::Foundation::IAsyncAction DetectReadinessAsync();
        void ApplyReadinessProjection();
        void RebuildProblemCards();
        // The measured one-line summary used by notices that must not assert
        // anything about which layers exist.
        std::wstring ReadinessSummaryLine() const;
        void OnSearchBoxKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void OnSearchResultItemClick(IInspectable const&, Microsoft::UI::Xaml::Controls::ItemClickEventArgs const&);
        void OnSearchLoadMore(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
        // Presentation-only handlers introduced by the three-screen refinement.
        void OnHeroPointerMoved(IInspectable const&, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&);
        void OnHeroPointerExited(IInspectable const&, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&);
        void OnChatBodySizeChanged(IInspectable const&, Microsoft::UI::Xaml::SizeChangedEventArgs const&);
        void OnRootSizeChanged(IInspectable const&, Microsoft::UI::Xaml::SizeChangedEventArgs const&);
        void OnHistoryViewChanged(IInspectable const&, Microsoft::UI::Xaml::Controls::ScrollViewerViewChangedEventArgs const&);
        void OnHistoryPointerWheelChanged(IInspectable const&, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&);
        void OnHistoryPointerPressed(IInspectable const&, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&);
        void OnHistoryPreviewKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
        void OnJumpToLatest(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);

    public:
        enum class SelectorContext
        {
            FirstRun,
            Startup,
            Switching
        };

        struct TurnTimelineBundle
        {
            mayasaba::ChatTurnRecord turn;
            std::vector<mayasaba::AgentChatResponseRecord> responses;
            std::vector<mayasaba::ChatReplyDraftRecord> drafts;
            std::vector<mayasaba::ChatReplyReviewRecord> reviews;
            std::optional<mayasaba::ConsolidatedChatReplyRecord> reply;
        };

    private:
        std::unique_ptr<mayasaba::Storage> storage_;
        mayasaba::SerialQueue selectorQueue_;
        // CLI readiness detection runs here, NOT on `selectorQueue_`. That lane has
        // one worker and serializes every store query in the application; a cold
        // CLI probe blocks inside `process.wait()` for seconds, so sharing the lane
        // made a Screen 2 filter refresh wait 7.88 s for three probes to finish
        // (measured; 0.10 s once detection had settled). Detection touches no
        // store state, so it needs its own lane rather than ordering against
        // writes it cannot affect. Readiness remains a read-only projection.
        mayasaba::SerialQueue readinessQueue_;
        bool selectionBusy_{false};
        bool projectClosed_{false}, navigationBusy_{false}, allowClose_{false}, pickerOpen_{false};
        size_t recentOffset_{0};
        std::vector<mayasaba::ProjectRecord> recentRecords_;
        std::string recentFilterText_;
        mayasaba::ProjectStatusFilter recentStatusFilter_{mayasaba::ProjectStatusFilter::All};
        uint64_t recentQueryGeneration_{0};
        size_t recentTotalMatching_{0};

        mayasaba::SearchController searchController_;
        Microsoft::UI::Xaml::Controls::Control searchReturnFocus_{nullptr};
        void OpenSearch();
        void CloseSearch();
        // The overlay is a flat surface. These two keep it that way: the first
        // restores the resting presentation (opaque, untranslated, unrotated) and
        // publishes it, the second bounds its height to the space that is really
        // free above the composer.
        // `publish` is false while the entrance transition is about to start: the
        // panel must not report "resting" for the instant before it reveals.
        void ResetSearchOverlayPresentation(bool publish = true);
        void UpdateSearchOverlayLayout();
        // `state` is "resting" when the panel has settled at its resting presentation
        // and "revealing" while the entrance transition is running.
        void PublishSearchOverlayPresentation(std::wstring const& state);
        // Publishes the hero's declared resting orientation for the hero art, so the
        // hero's perspective stays observable independently of the overlay. The
        // orientation is read from `source` (the element carrying the transform) and
        // published on `target`, which must be an element that has an AutomationPeer:
        // a plain <Grid> with no AutomationProperties.Name creates none, and
        // SetItemStatus on one is unreadable in both the Control and Raw UIA views.
        void PublishHeroOrientation(Microsoft::UI::Xaml::FrameworkElement const& source,
                                    Microsoft::UI::Xaml::FrameworkElement const& target,
                                    std::wstring const& label);
        // The overlay's published state and the layout numbers behind its height
        // bound. They travel with the surface's own status so a reader can tell a
        // deliberately bounded panel from a collapsed one.
        std::wstring searchOverlayState_{L"resting"};
        std::wstring searchOverlayLayoutMetrics_{};
        // The Chat screen's own layout measurements, published with the overlay so
        // a reader can see which row took the space.
        std::wstring PublishChatLayoutMetrics();
        // The height the Action Center card and the CLI cards divide between them,
        // and whether a CLI card was claiming a share of it. Both cards bound
        // themselves from the same figure; publishing it distinguishes "the pool
        // was too small to show two cards" from "the division arithmetic was
        // wrong", which the element rects alone cannot tell apart.
        double headerCardPool_{0.0};
        bool headerCardsPresent_{false};
        // Measures the overlay against the settled screen geometry. The
        // measurement is taken twice: once during the layout pass that triggered
        // it, and once on the dispatcher queue after the layout has settled.
        void ApplySearchOverlayLayout();
        bool searchOverlayLayoutQueued_{false};
        // Height reserved for the paging action on a pass where it is Visible but
        // has not been measured yet. `ActualHeight()` is 0 for an element that was
        // Collapsed when the previous pass measured it, and budgeting that 0
        // starves the row it belongs to. See ApplySearchOverlayLayout.
        static constexpr double kPagingActionNominalHeight = 40.0;
        bool responsiveLayoutQueued_{false};
        winrt::fire_and_forget ExecuteSearchAsync(mayasaba::SearchPageRequest req);
        void RenderSearchResults(bool isAppend);
        void NavigateToMessage(std::string const& submissionId);
        // Reveals one message already realized in the timeline: bring into view,
        // keyboard focus and a timed elevation highlight. The navigation coroutine
        // calls this after a windowed history load as well.
        void RevealMessageAtIndex(int32_t index);
        // Search-navigation into history the current page does not hold: resolves
        // the submission's storage row identity, loads one bounded window centered
        // on it, rebuilds the timeline from that window, and then reveals it. Loads
        // at most one; superseded or foreign results are refused with a notice.
        winrt::fire_and_forget RevealMessageFromHistory(std::string submissionId, std::string projectId, uint64_t gen);

        std::optional<mayasaba::SelectionRequest> collisionRequest_, createRequest_;
        std::string parentIdentity_;
        Microsoft::UI::Xaml::Controls::Control returnFocus_{nullptr};
        winrt::fire_and_forget SelectAsync(mayasaba::SelectionRequest request);
        winrt::fire_and_forget NavigateAsync(bool exit);
        winrt::fire_and_forget ChangeClosureAsync(bool closed);
        void ReturnToChat();
        bool BeginSelection();
        bool FinishSelection(uint64_t gen);
        std::string activeProject_;
        SelectorContext selectorContext_{SelectorContext::FirstRun};
        std::string collisionTargetProjectId_;
        // True when the store already held a pre-binding draft written by an older build.
        // It is disclosed once when that text is carried into a project, and never deleted.
        bool legacyDraftPresent_{false};
        bool suppressDraft_{false};
        bool busy_{false};
        // Per-Windows-user composer keyboard mode: true = Enter sends,
        // false = Enter inserts a newline and Ctrl+Enter sends.
        bool composerEnterSends_{true};
        std::string pendingAttemptId_;
        std::string pendingAttemptProject_;
        std::string pendingAttemptBody_;
        Microsoft::UI::Xaml::DispatcherTimer draftTimer_{nullptr};
        std::atomic<uint64_t> draftGeneration_{0};
        // Ongoing application maintenance workflow (D06).
        Microsoft::UI::Xaml::DispatcherTimer maintenanceTimer_{nullptr};
        std::atomic<bool> maintenanceInFlight_{false};
        std::atomic<bool> maintenanceCancelled_{false};
        winrt::Windows::Foundation::IAsyncAction RunMaintenanceWorkflowAsync();
        Microsoft::UI::Xaml::DispatcherTimer highlightResetTimer_{nullptr};
        winrt::weak_ref<Microsoft::UI::Xaml::FrameworkElement> highlightedElement_{nullptr};
        double highlightedRestingElevation_{0.0};

        // UI-thread frame presentation and typing latency measurement
        winrt::event_token renderingToken_{};
        bool perfEnabled_{false};
        static constexpr size_t kMaxPerfSamples = 5000;
        std::string perfLogPath_;
        LARGE_INTEGER perfFreq_{};
        LARGE_INTEGER lastRenderQpc_{};
        LARGE_INTEGER lastInputQpc_{};
        LARGE_INTEGER lastScrollQpc_{};
        Microsoft::UI::Xaml::DispatcherTimer scrollIdleTimer_{nullptr};
        uint64_t totalFramesRendered_{0};
        uint64_t droppedFrames_{0};
        uint64_t stallFrames_{0};
        uint64_t droppedScrollFrames_{0};
        double maxFrameMs_{0.0};
        double maxScrollFrameMs_{0.0};
        double totalFrameMs_{0.0};
        std::vector<double> typingLatencies_;
        std::vector<double> scrollFrameTimes_;
        void InitLayoutTrace();
        void CaptureLayoutTrace();
        Microsoft::UI::Xaml::DispatcherTimer layoutTraceTimer_{nullptr};
        std::ofstream layoutTraceFile_;
        LARGE_INTEGER layoutTraceFrequency_{}, layoutTraceStart_{};
        size_t layoutTraceSamples_{};
        // Dev-diagnostic event trace, MAYASABA_UI_TRACE opt-in (value = output
        // file path). The layout trace above samples geometry on a timer; this
        // records the chat-history control-flow decisions (page adoption,
        // prepend triggers and their anchor compensation, scroll-to-end passes)
        // as they happen, so a redominated reproducible observation of the
        // asynchronous sequence needs no UIA inference. Metadata only: counts,
        // offsets and row ids, never message text. Line-capped so an
        // accidentally shipped run cannot grow without bound.
        void InitUiTrace();
        void UiTraceEvent(char const* label, std::string const& fields = {});
        std::ofstream uiTraceFile_;
        LARGE_INTEGER uiTraceFrequency_{}, uiTraceStart_{};
        mayasaba::ui::UiTraceBudget uiTraceBudget_;
        std::mutex uiTraceMutex_;

        void InitPerfMeasurement();
        void RecordInputEvent();
        void OnRendering(IInspectable const& sender, IInspectable const& args);
        void FlushPerfLog();

        std::unique_ptr<mayasaba::AttachmentService> attachmentService_;
        std::vector<mayasaba::AttachmentCandidate> draftAttachments_;
        // Atomic because a coroutine guard may release the reservation while the
        // window is already closing, when no interface thread is left to own it.
        std::atomic<bool> attachmentsPreparing_{false};
        // True while the durable draft attachment set is being re-derived off the UI thread.
        // Send is disabled during this window: the in-memory list is not yet the whole set,
        // and submitting from a partial set would silently omit an attachment the user
        // already attached.
        bool draftAttachmentsLoading_{false};
        // Identifies the most recently started draft-attachment load. A completion only
        // clears draftAttachmentsLoading_ if it is still the latest, so two overlapping
        // loads cannot re-enable Send while one of them is still running.
        uint64_t draftAttachmentsLoadSeq_{0};
        winrt::fire_and_forget AttachFilesAsync();
        void RenderAttachmentChips();
        void RemoveDraftAttachment(std::string const& id);
        // Persists the removal and deletes the staged copy on the controlled background
        // path. Both touch SQLite and the filesystem, so neither may run on the UI thread.
        winrt::fire_and_forget RemoveDraftAttachmentAsync(std::string projectId, std::string id);

        // ------------------------------------------------------------------
        // Attachment and submission admission.
        //
        // The interface is not the authority: disabling a button is presentation.
        // These helpers exist so every entry point - picker, desktop drop, direct
        // service call, Enter key and the Send button - asks ONE question, and so the
        // reservation is taken synchronously before the first suspension point.
        // Storage enforces the durable rules independently; see
        // Storage::RefusePendingManifestMutation_locked.
        // ------------------------------------------------------------------
        mayasaba::AttachmentAdmissionState CurrentAdmissionState() const;
        mayasaba::AttachmentAdmissionResult CanBeginAttachmentIngestion() const;
        mayasaba::AttachmentAdmissionResult CanSendNow() const;
        void ShowAdmissionRefusal(mayasaba::AttachmentAdmissionFailure failure, wchar_t const* attemptedAction);

        // Releases the ingestion reservation on every exit, including a coroutine that
        // is destroyed while closing. A token that no longer owns the slot cannot
        // release it, so a stale completion never frees a newer operation's reservation.
        struct IngestionGuard
        {
            IngestionGuard() = default;
            IngestionGuard(MainWindow* owner, std::uint64_t acquired) : self(owner), token(acquired) {}
            IngestionGuard(IngestionGuard const&) = delete;
            IngestionGuard& operator=(IngestionGuard const&) = delete;
            ~IngestionGuard();
            void Release();

            MainWindow* self{nullptr};
            std::uint64_t token{0};
        };

        // The typed reconciliation command. Reconcile Send and the Action Center both
        // route through this; neither is allowed to be an ordinary Send in disguise.
        enum class ReconcileOutcome
        {
            Started,
            // Nothing is locked for this project.
            NotPending,
            // The locked submission belongs to a different project than the visible one.
            WrongProject,
            // The caller named a record that is no longer the locked one: stale, not an
            // invitation to reconcile whatever happens to be locked now.
            WrongSubmission,
            // Admission refused: another material operation is running.
            Refused
        };
        ReconcileOutcome ReconcileSubmission(std::string const& expectedSubmissionId = std::string{});
        // True while this attachment's durable removal has not settled. The chip stays
        // visible until then: a disappearing chip is a UI projection, never a receipt.
        bool IsRemovalPending(std::string const& id) const;

        mayasaba::AttachmentOperationSlot attachmentIngestionSlot_;
        int attachmentRemovalsInFlight_{0};
        std::vector<std::string> removalPendingIds_;

        // Re-derives the draft attachment set from durable records plus staged bytes.
        // Reading records, hashing staged copies and writing the reverified set are all
        // storage or filesystem work, so they run on the background lane; the resulting
        // chips are applied on the UI thread.
        winrt::fire_and_forget LoadDraftAttachmentsAsync(std::string projectId, uint64_t gen);
        void UpdateComposerState();

        // ------------------------------------------------------------------
        // Presentation state. None of this is domain state: it never gates an
        // action, never delays Stop and never confirms persistence.
        // ------------------------------------------------------------------

        // Shared motion and elevation utility. Every transition and every shadow on
        // all three screens goes through it, so reduced motion and high contrast
        // are enforced in exactly one place.
        mayasaba::ui::MotionController motion_;
        // The virtualized timeline. Cards are built on realization.
        winrt::com_ptr<mayasaba::ui::TimelineRenderer> timeline_;
        winrt::Windows::UI::ViewManagement::UISettings uiSettings_{nullptr};
        winrt::Windows::UI::ViewManagement::AccessibilitySettings accessibilitySettings_{nullptr};
        winrt::event_token animationsEnabledChangedToken_{};
        winrt::event_token highContrastChangedToken_{};
        bool motionSubscriptionActive_{false};
        bool highContrastSubscriptionActive_{false};
        std::atomic<bool> windowClosed_{false};
        bool animationsEnabled_{true};
        bool highContrast_{false};
        // Adaptive layout state, so a size change does not rebuild the screen.
        bool compactChatBody_{false};
        bool tightChatBody_{false};
        bool heroArtVisible_{true};
        bool readinessStacked_{false};
        bool narrowLayout_{false};
        bool chatHeaderNarrow_{false};
        bool chatHeaderInitialized_{false};

        // ------------------------------------------------------------------
        // CLI readiness projection (Agent Gateway, layer 4)
        // ------------------------------------------------------------------
        // The last detection result for each CLI, in `gateway::Cli` order. It is a
        // read-only projection of an observation: it never gates Chat, folder
        // selection, Send, drafts, history or project switching, and nothing here
        // launches a working session. Detection runs on `readinessQueue_` because a
        // cold probe takes seconds, and only the resulting text is applied on the
        // UI thread.
        std::array<std::optional<mayasaba::gateway::Detection>, mayasaba::gateway::kCliCount> readiness_;
        // Incremented per detection pass so a superseded pass cannot paint its
        // result over a newer one.
        uint64_t readinessGeneration_{0};
        // The pinned executable per CLI, as chosen by the user. Empty until the
        // user selects one; D-11 forbids discovery from filling this in for a
        // CLI that has more than one verified candidate.
        std::array<std::wstring, mayasaba::gateway::kCliCount> readinessPinnedPath_{};
        std::array<std::optional<mayasaba::CliPinRecord>, mayasaba::gateway::kCliCount> savedCliPins_{};
        std::array<bool, mayasaba::gateway::kCliCount> cliPinUserConfirmed_{};
        // Reading stability. `following_` is true only while the reader is at the
        // end of the timeline; `unseen_` counts entries appended since then.
        bool following_{true};
        std::size_t unseen_{0};
        // True while a scroll-to-end request has not yet landed at the bottom.
        bool pendingScrollToEnd_{false};
        bool scrollingToEnd_{false};
        double lastScrollTarget_{-1.0};
        // Reader scroll and navigation ownership tracking (D04)
        mayasaba::ui::ReaderScrollPolicy readerScrollPolicy_;
        double lastObservedScrollOffset_{0.0};
        void RecordReaderInteraction(char const* reason);
        void RecordReaderInput(char const* reason);
        // Set only by the opt-in fixture harness; production startup leaves it false.
        bool fixturesActive_{false};
        // Set for exactly one refresh when a confirmed first save moves the composer.
        bool showChatDockTransition_{false};
        std::string fixtureMode_;

        // Action Center read-only projection state and presenter.
        mayasaba::ActionCenterPresenter actionCenterPresenter_;
        mayasaba::ActionCenterFlightOwner actionCenterFlightOwner_;
        bool actionCenterDismissed_{true};
        uint64_t actionCenterRefreshSeq_{0};

        // Command palette state. The visible entries are the filtered catalog
        // rendered into the list; each list item carries its catalog index.
        bool commandPaletteOpen_{false};
        std::vector<mayasaba::ui::CommandEntry> commandPaletteEntries_;

        // Paging identity and guards
        bool actionCenterPaging_{false};
        uint64_t actionCenterPagingSeq_{0};
        uint64_t actionCenterActivePagingId_{0};

        std::string actionCenterContinuationToken_;
        std::vector<mayasaba::ActionCenterItem> actionCenterItems_;
        // True while the source-linked detail is expanded. It survives a refresh so a
        // controller refresh does not close what the reader opened.
        bool actionCenterDetailsOpen_{false};

        // Council comparison sheet state. The generation is incremented when a load
        // starts and again whenever the sheet closes or the project changes, so a
        // completion that lands afterwards paints nothing.
        bool councilComparisonOpen_{false};
        uint64_t councilComparisonGeneration_{0};

        // Diff inspector sheet state (UXE-03). The generation is incremented when
        // a load starts and again whenever the sheet closes or the project
        // changes, so a completion that lands afterwards paints nothing.
        bool diffInspectorOpen_{false};
        uint64_t diffInspectorGeneration_{0};

        // Evidence timeline sheet state (UXE-07). The generation is incremented
        // when a load starts and again whenever the sheet closes or the project
        // changes, so a completion that lands afterwards paints nothing.
        bool evidenceTimelineOpen_{false};
        uint64_t evidenceTimelineGeneration_{0};

        // Recovery inspector sheet state (UXE-10). Same generation discipline:
        // a superseded completion can never paint into a newer sheet.
        bool recoveryInspectorOpen_{false};
        uint64_t recoveryInspectorGeneration_{0};

        // Research viewer sheet state (UXE-08). Same generation discipline: a
        // superseded completion can never paint into a newer sheet.
        bool researchViewerOpen_{false};
        uint64_t researchViewerGeneration_{0};
        // One inspected file. `input` keeps the digest-verified bytes exactly as
        // DiffContentStore returned them, so an elided run can be re-projected
        // with more context without another store read; `view` is what is shown.
        struct DiffInspectorFile
        {
            std::string publicationId;
            mayasaba::ui::DiffFileInput input;
            mayasaba::ui::DiffView view;
        };
        std::vector<DiffInspectorFile> diffInspectorFiles_;
        // The line rows currently realized, so a search hit can be revealed.
        // `element` is the row's host Border, which carries the match highlight.
        struct DiffInspectorRow
        {
            std::size_t fileIndex{0};
            std::size_t hunkIndex{0};
            std::size_t lineIndex{0};
            Microsoft::UI::Xaml::Controls::Border element{nullptr};
        };
        std::vector<DiffInspectorRow> diffInspectorRows_;
        struct DiffInspectorMatch
        {
            std::size_t fileIndex{0};
            std::size_t hunkIndex{0};
            std::size_t lineIndex{0};
        };
        std::vector<DiffInspectorMatch> diffMatches_;
        int diffMatchIndex_{-1};
        Microsoft::UI::Xaml::Controls::Border diffMatchedRow_{nullptr};
        // Evidence export generation. Incremented when an export starts, so a
        // completion that lands after a newer export, a project change or a closing
        // window is discarded: it neither writes nor paints.
        std::atomic_uint64_t evidenceExportGeneration_{0};

        // Drop handling guard and production ingestion coordinator
        // Guards retrieval only (GetStorageItemsAsync). The ingestion reservation that
        // covers validation and preparation lives in attachmentIngestionSlot_, because
        // a drop hands off to ProcessCandidatePathsAsync before either of those begins.
        std::atomic<bool> dropProcessing_{false};
        mayasaba::AttachmentIngestionCoordinator ingestionCoordinator_;

        // Attachment inspection & preview state
        std::atomic<uint64_t> inspectionRequestSeq_{0};
        Microsoft::UI::Xaml::FrameworkElement activeInspectionOrigin_{nullptr};

        // Incremental timeline rendering. Only entries appended after the first
        // render animate, so restored history never replays an insertion transition.
        std::string renderedProject_;
        std::size_t renderedCount_{0};
        // Which controller condition the trailing condition card currently shows.
        // -1 means no condition card is present.
        int renderedConditionKind_{-1};
        // Whether the reader has the condition card's detail expanded. Persisted
        // across the card's rebuild so an open detail is never closed by an update.
        bool conditionDetailsOpen_{false};

        // History pagination state for bounded loading and infinite scroll up.
        std::int64_t historyOldestRowId_{0};
        bool historyHasMore_{false};
        bool historyLoading_{false};
        uint64_t historyLoadSeq_{0};
        // The at-top reading of the previous OnHistoryViewChanged event. The
        // prepend trigger requires the current and the previous read to both
        // sit at the top: during a post-save reload the ScrollViewer reports
        // one transient at-top sample mid-transition before the pending
        // scroll-to-end lands (measured in f4r5-run4 at t+53200.4ms), and a
        // trigger fired on that single sample prepends pages the reader never
        // asked for and its compensation then drags the reader off the bottom.
        bool lastViewAtTop_{false};

        std::atomic_uint64_t selectorGeneration_{0};

        void ApplyMotionPreference();
        // Observes WM_SETTINGCHANGE on the main window. UISettings.AnimationsEnabled
        // reads the current preference live, but its changed event was measured not
        // to be delivered for the animation setting in this environment, so the OS
        // broadcast is the signal the window can actually observe. MotionPreference.h
        // decides which sections may re-read it.
        static LRESULT CALLBACK SettingChangeSubclassProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR refData);
        void ApplyHeroMotion(bool running);
        void ApplyChatHeroMotion(bool running);
        // Removes the stage perspective and the sculpted rotations in high contrast.
        void ApplyHeroPerspective(bool decorative);
        void ApplyHighContrast();
        // Repaints imperatively built surfaces after a live light/dark switch. It
        // recolours the shared brush instances in place, so focus, reading position and
        // expanded details survive; it never rebuilds a card.
        void ApplyThemeChange();
        winrt::event_token actualThemeChangedToken_{};
        bool themeSubscriptionActive_{false};
        void RevokeThemeSubscription();
        void RevokeMotionSubscription();
        void RevokeAccessibilitySubscription();
        void ApplyElevationCues();
        void ShowWelcome();
        void ShowFolder(SelectorContext context = SelectorContext::FirstRun);
        void ShowChat();
        winrt::fire_and_forget LoadChatAsync(std::string id, uint64_t gen);
        winrt::fire_and_forget InitializeStoreAsync();
        winrt::fire_and_forget SaveProjectDraftAsync(std::string id, std::string text, uint64_t draftGen);
        // Rebuilds or extends the timeline from historyCache_. `dockTransition` is
        // true only for the first confirmed save, which animates the connected Dock.
        void RenderHistory(bool dockTransition = false);
        // Loads older messages when the user scrolls near the top of the history.
        winrt::fire_and_forget LoadOlderHistoryAsync(uint64_t gen);
        // Re-measures the anchor row's slot after an older-page prepend and
        // re-applies the reading-anchor target while the virtualizing panel
        // refines the inserted rows' heights. The scroll extent is the wrong
        // instrument for this: it counts the inserted rows at the panel's
        // unrealized estimate (f4r5-run11/12 measured 81.12 px/row in the
        // extent against ~89 px/row in the positioning model), so an
        // extent-based target cannot see the gap it creates. Bounded to four
        // passes; aborts on supersession, a scroll-to-end pass, or the reader
        // scrolling away from the applied position.
        winrt::fire_and_forget ReconcileHistoryAnchorAsync(uint64_t gen, uint64_t loadSeq,
            double anchorOffset, int32_t anchorIndex, double target, uint64_t readerGenAtStart);
        // Publishes the physically visible top row on HistoryScroller's ItemStatus as
        // `top-visible=<submissionId>`, read from the realized rows' scroller-frame
        // transforms (the same instrument as the reconcile `r`). This is a read-only
        // projection, not authority; it exists so criterion 23's oracle can measure
        // the physical top edge rather than the realization buffer's top edge.
        // `pending` (set by the prepend path) invalidates a stale pre-prepend value;
        // `unknown` is published when no realized row intersects the viewport top.
        // Bounded to a probe window around the estimated visible index; never throws.
        void PublishTopVisibleRow(std::wstring const& status);
        // False means the loaded history is a bounded window from a search jump
        // whose bottom is NOT necessarily the project's newest saved message.
        // LoadChatAsync's newest-page load sets it true; only RevealMessageFromHistory
        // sets it false. Jump to Latest must restore the newest page when it is false,
        // because scrolling to the end of a jumped-to window would present the window's
        // bottom as "latest" when newer saved messages exist outside it.
        bool historyIsNewestWindow_{false};
        void ApplyChatLayout(bool dockTransition);
        void ApplyResponsiveLayout();
        void QueueResponsiveLayout();
        // Keeps every full CLI name visible: the readiness entries are compact on a
        // wide window and stack vertically on a narrow one.
        void ApplyReadinessLayout(double width);
        void UpdateJumpToLatest();
        void ScrollToEnd();
        // Attempts to land at the end of the timeline and keeps retrying while the
        // request is outstanding: the repeater's extent is not current until its
        // newly created elements have been measured, so a single ChangeView can
        // target a stale maximum and leave the newest entry just below the fold.
        void TryScrollToEnd();
        void CopyToClipboard(winrt::hstring const& text);
        // The single projection from a durable Contribution to a timeline entry.
        // Restored history and newly appended history both use it, so an
        // attachment-bearing message cannot render differently depending on which
        // path realized it.
        static mayasaba::ui::TimelineEntry ContributionEntry(mayasaba::Contribution const& item);
        std::vector<mayasaba::ui::TimelineEntry> ProjectHistoryEntries() const;
        mayasaba::ui::TimelineEntry ConditionCard() const;
        // Identifies which controller condition the rendered card shows, so an
        // unchanged condition does not rebuild its card and close an open detail.
        int ConditionKind() const;
        std::vector<mayasaba::Contribution> historyCache_;
        std::vector<TurnTimelineBundle> turnBundles_;
        std::vector<mayasaba::AgentSessionRecord> sessionCache_;
        std::vector<mayasaba::WorkflowRunRecord> workflowCache_;
        std::vector<mayasaba::TaskRecord> taskCache_;
        std::vector<mayasaba::ValidationVerdictStorageRecord> validationCache_;
        std::vector<mayasaba::DeliverySummaryStorageRecord> deliveryCache_;
        std::map<std::string, std::string> workflowIdByTaskId_;
        std::string renderedTurnSignature_;
        std::string ComputeTurnRenderSignature() const;

        std::unique_ptr<mayasaba::orchestrator::TurnOrchestrator> orchestrator_;
        std::unique_ptr<mayasaba::orchestrator::WorkflowCoordinator> workflow_;
        mayasaba::SerialQueue orchestratorQueue_;
        bool startInFlight_{false};
        std::atomic<bool> turnRunInFlight_{false};
        std::atomic<bool> workflowRunInFlight_{false};
        std::mutex testHookMutex_;
        std::string oneShotWithholdReceiptMatch_;

        winrt::fire_and_forget HandleTimelineActionAsync(std::string actionId);

        winrt::fire_and_forget StartSessionsAsync(std::string projectId, uint64_t gen);
        winrt::fire_and_forget PauseSessionsAsync(std::string projectId, uint64_t gen);
        winrt::fire_and_forget ResumeSessionsAsync(std::string projectId, uint64_t gen);
        winrt::fire_and_forget StopSessionsAsync(std::string projectId, uint64_t gen);
        winrt::fire_and_forget RunTurnsForProjectAsync(std::string projectId, uint64_t gen);
        winrt::fire_and_forget RefreshTurnsOnlyAsync(std::string projectId, uint64_t gen);
        void UpdateSessionControlStates();
        // Neither returns a result: queuing a save is not a persistence receipt, so no
        // caller may treat a `true` as confirmed preservation. Failures surface through
        // ShowNotice from the background completion instead.
        void PersistDraft();
        void SendCurrent();
        winrt::fire_and_forget SubmitAsync(std::string id, std::string submission, std::string text);
        void ShowNotice(winrt::hstring const& text, bool error=false);
        void RefreshRecentProjects();
        winrt::fire_and_forget RefreshRecentProjectsAsync(uint64_t gen);
        void UpdateCreateFolderState();
        void OpenProjectById(std::string const& id);
        winrt::fire_and_forget OpenProjectByIdAsync(std::string id, uint64_t gen);
        winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> PickFolderDialogAsync();
        winrt::fire_and_forget LocateProjectAsync(std::string id);
        winrt::fire_and_forget PickFolderAsync();
        winrt::fire_and_forget OnCreateAndOpenFolderAsync();
        void InspectAttachment(std::string const& attachmentId);
        winrt::fire_and_forget InspectAttachmentAsync(std::string attachmentId, Microsoft::UI::Xaml::FrameworkElement originControl = nullptr);
        void CloseAttachmentPreview();
        winrt::fire_and_forget LoadMoreActionCenterItemsAsync(uint64_t gen);
        winrt::fire_and_forget ProcessCandidatePathsAsync(std::vector<std::wstring> candidatePaths);
    };
}
namespace winrt::Mayasaba::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow> {};
}
