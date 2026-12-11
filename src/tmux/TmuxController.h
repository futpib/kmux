/*
    SPDX-FileCopyrightText: 2025 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef TMUXCONTROLLER_H
#define TMUXCONTROLLER_H

#include <QElapsedTimer>
#include <QKeySequence>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QSize>
#include <QTimer>

#include <functional>

#include "TmuxWorkspaceSnapshot.h"
#include "konsoleprivate_export.h"

namespace Konsole
{

class Session;
class TmuxFormatSpec;
class TmuxGateway;
class TmuxLayoutNode;
class TmuxPaneManager;
class TmuxLayoutManager;
class TmuxResizeCoordinator;
class TmuxPaneStateRecovery;
class ViewManager;

class KONSOLEPRIVATE_EXPORT TmuxController : public QObject
{
    Q_OBJECT
public:
    enum class State { Idle, Initializing, ApplyingLayout, Dragging };

    TmuxController(TmuxGateway *gateway, ViewManager *viewManager, QObject *parent = nullptr);
    ~TmuxController() override;

    void initialize();
    void cleanup();
    void sendClientSize();
    bool shouldSuppressResize() const;
    // Swap the control-mode transport after a drop. Keeps pane sessions, the
    // learned session name, and hide/showOnlyWindow restrictions so reconnect
    // can reattach without closing the MainWindow or duplicating tabs.
    void rebindGateway(TmuxGateway *gateway);
    bool explicitDetach() const;
    void clearExplicitDetach();
    int restrictedWindowId() const;

    enum class NewWindowPlacement {
        AtEnd,
        AfterCurrent
    };

    // Callback receives the new window id, or -1 on failure.
    using NewWindowCallback = std::function<void(int newWindowId)>;
    void requestNewWindow(const QString &directory = QString(), NewWindowCallback callback = nullptr, NewWindowPlacement placement = NewWindowPlacement::AtEnd);
    void requestNewWindow(const QString &directory, NewWindowPlacement placement);
    // Create a new detached tmux session on the same server and switch the
    // control client to it. The callback (if provided) receives the new
    // session id, or -1 on failure — it fires after the switch has been
    // dispatched but before tmux's %session-changed notification lands.
    using NewSessionCallback = std::function<void(int newSessionId)>;
    void requestNewSession(NewSessionCallback callback = nullptr);
    void requestSplitPane(int paneId, Qt::Orientation orientation, const QString &directory = QString());
    void requestClosePane(int paneId);
    void requestCloseWindow(int windowId);
    void requestSwapPane(int srcPaneId, int dstPaneId);
    void requestMovePane(int srcPaneId, int dstPaneId, Qt::Orientation orientation, bool before);
    void requestClearHistory(Session *session);
    void requestClearHistoryAndReset(Session *session);
    void requestToggleZoomPane(int paneId);
    void requestBreakPane(int paneId);
    void requestDetach();
    void requestSelectWindow(int windowId);
    void requestSelectPane(int paneId);
    void requestSwitchSession(int sessionId);

    // Asynchronously query tmux for all sessions on the server.
    // Callback receives the session/window/pane tree plus tmux's
    // `#{host_short}` (used by the tree-row formatter to suppress
    // default PS1-set "user@host" pane titles, matching upstream
    // tmux's window-tree.c behavior).
    struct PaneDescriptor {
        int paneId = -1;
        QString title;
        QString command; // pane_current_command, e.g. "claude", "bash", "vim"
        bool active = false;
    };
    struct WindowDescriptor {
        int windowId = -1;
        QString name;
        QString flags; // tmux window_flags, e.g. "*", "-", "!"
        bool active = false;
        QList<PaneDescriptor> panes;
    };
    struct SessionDescriptor {
        int sessionId = -1;
        QString name;
        bool active = false;
        QList<WindowDescriptor> windows;
    };
    using TreeCallback = std::function<void(QList<SessionDescriptor>, QString hostShort)>;
    void queryTree(TreeCallback callback);

    bool hasPane(int paneId) const;
    int activePaneId() const;
    int paneIdForSession(Session *session) const;
    int windowIdForPane(int paneId) const;
    int windowCount() const;
    int paneCountForWindow(int windowId) const;
    QList<int> panesForWindow(int windowId) const;
    Session *sessionForPane(int paneId) const;
    int sessionId() const;
    QString sessionName() const;

    const QMap<int, int> &windowToTabIndex() const;

    TmuxWorkspaceSnapshot workspaceSnapshot() const;
    QList<int> visibleWindowIndexes() const;
    int activeWindowIndex() const;

    enum class WorkspaceRestoreResult {
        WarmReattach,
        ColdRestore,
        Failed,
    };
    using WorkspaceRestoreCallback = std::function<void(WorkspaceRestoreResult, const QString &)>;

    // Rebuild a saved session only when the tmux server PID and session
    // creation timestamp prove that the original server/session did not
    // survive. A live tmux session always wins over the disk snapshot.
    void restoreWorkspace(const TmuxWorkspaceSnapshot &snapshot, const QString &launchToken, WorkspaceRestoreCallback callback);

    // Restore which tmux windows belonged to this kmux MainWindow. The stable
    // tmux window index is used because @window IDs do not survive a reboot.
    void restrictToWindowIndexes(const QList<int> &indexes);
    void restoreActiveWindowIndex(int index);

    // Hide a window on this controller's side: remove its tab and pane
    // sessions, and ignore future tmux events for it. The tmux window itself
    // is not touched. Used by detach-tab on the source MainWindow.
    void hideWindow(int windowId);

    // Undo a previous hideWindow: remove the window from the hidden set and
    // re-query tmux for its layout so the tab reappears. Used by merge-tab
    // on the target (canonical) MainWindow.
    void unhideWindow(int windowId);

    // Restrict this controller to display only the given tmux window.
    // All other windows are treated as hidden. Used by detach-tab on the
    // newly spawned MainWindow. Must be called before the controller
    // processes any events for the session attachment.
    void showOnlyWindow(int windowId);

    TmuxGateway *gateway() const;
    ViewManager *viewManager() const
    {
        return _viewManager;
    }

    // Prefix key + bindings, populated asynchronously after attach. Emits
    // prefixBindingsChanged() when (re-)loaded so UI can bind the shortcut.
    struct PrefixBinding {
        QString keyToken;
        QString command;
    };
    QKeySequence prefixShortcut() const;
    // The prefix as tmux's own key token (e.g. "C-b"), straight from
    // `show-options -gv prefix`. The palette needs this to recognise a re-press
    // of the prefix key when a modifier was dropped (see TmuxPrefixPalette).
    QString prefixToken() const;
    const QList<PrefixBinding> &prefixBindings() const;
    void enterCopyMode();
    void executePrefixCommand(const QString &command);

Q_SIGNALS:
    void initialWindowsOpened();
    void detached();
    void prefixBindingsChanged();

private Q_SLOTS:
    void onLayoutChanged(int windowId, const QString &layout, const QString &visibleLayout, bool zoomed);
    void onWindowAdded(int windowId);
    void onWindowClosed(int windowId);
    void onWindowRenamed(int windowId, const QString &name);
    void onWindowPaneChanged(int windowId, int paneId);
    void onSessionChanged(int sessionId, const QString &name);
    void onSessionWindowChanged(int sessionId, int windowId);
    void onSubscriptionChanged(const QString &name, int sessionId, int windowId, int windowIndex, int paneId, const QString &value);
    void onTabMoved(int from, int to);
    void onPanePaused(int paneId);
    void onExit(const QString &reason);

private:
    void identifyControlClient();
    void maybeReplayClientSizes();
    void setState(State newState);
    bool isWindowVisible(int windowId) const;
    bool isPaneOwnedByOtherWindow(int paneId, int excludedWindowId) const;
    void applyZoomStateFromVisibleLayout(int windowId, const QString &visibleLayout, bool zoomed);
    static bool parseListWindowsLine(const QString &line, int &windowId, int &windowIndex, QString &windowName, QString &layout);

    void applyWindowLayout(int windowId, const TmuxLayoutNode &layout);
    int windowIdAtTabIndex(int tabIndex) const;
    int tabIndexForWindow(int windowId) const;
    void rebuildWindowToTabIndex();
    void scheduleTabOrderReconcile();
    void reconcileTabOrder();
    void syncTmuxOrderFromTabs();
    void refreshWindowIndexesForTabSync();
    void enableWindowIndexSubscription();
    bool focusPane(int paneId);
    void maximizePaneInWindow(int windowId, int paneId, const QSize &gridSize);
    void clearMaximizeInWindow(int windowId);
    void refreshPaneTitles();
    void refreshWorkspaceSnapshot();
    void sendWorkspaceSnapshotQuery();
    void resetWorkspaceSnapshotQuery();
    void handleListWindowsResponse(bool success, const QString &response, const TmuxFormatSpec &spec);
    void removeStaleWindowsAndPanes(const QSet<int> &newWindowIds, const QSet<int> &newPaneIds);
    void queryPrefixBindings();
    // Enable tmux control-mode flow control (pause-after) so a suspended/stalled
    // client can't wedge the server. Idempotent; safe to call on every init.
    void enableFlowControl();
    void pauseUnownedPane(int paneId);
    void connectGatewaySignals();

    QPointer<TmuxGateway> _gateway;
    ViewManager *_viewManager;

    TmuxPaneManager *_paneManager;
    TmuxLayoutManager *_layoutManager;
    TmuxResizeCoordinator *_resizeCoordinator;
    TmuxPaneStateRecovery *_stateRecovery;

    QMap<int, int> _windowToTabIndex;
    QMap<int, int> _windowIndexes;
    QMap<int, QList<int>> _windowPanes;
    QSet<int> _zoomedWindows;
    QSet<int> _hiddenWindows;
    QSet<int> _pausedOutputPanes;
    int _restrictedWindowId = -1;

    bool shouldShowWindow(int windowId) const;

    QKeySequence _prefixShortcut;
    QString _prefixToken;
    QList<PrefixBinding> _prefixBindings;

    QTimer *_paneTitleTimer;
    QTimer *_workspaceSnapshotTimer;
    bool _workspaceSnapshotDirty = false;
    bool _workspaceSnapshotInFlight = false;
    quint64 _workspaceSnapshotEpoch = 0;
    QElapsedTimer _workspaceSnapshotClock;
    QTimer *_tabOrderReconcileTimer;
    QTimer *_tabOrderSyncTimer;

    QString _sessionName;
    TmuxWorkspaceSnapshot _workspaceSnapshot;
    QMap<int, int> _restoredWindowIds; // saved window index -> rebuilt @window id
    int _sessionId = -1;
    State _state = State::Idle;
    int _activePaneId = -1;
    QString _controlClientName;
    QString _staleControlClientName;
    bool _controlClientQueryStarted = false;
    bool _staleControlClientHandled = true;
    bool _windowsInitializedAfterRebind = true;
    bool _reconnectSizingPending = false;
    bool _flowControlEnabled = false;
    bool _windowIndexSubscriptionEnabled = false;
    bool _reorderingTabs = false;
    bool _tabOrderDirty = false;
    bool _tabOrderSyncInFlight = false;
    bool _explicitDetach = false;
};

} // namespace Konsole

#endif // TMUXCONTROLLER_H
