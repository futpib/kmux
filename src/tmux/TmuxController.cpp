/*
    SPDX-FileCopyrightText: 2025 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "TmuxController.h"

#include "TmuxCommand.h"
#include "TmuxGateway.h"
#include "TmuxLayoutManager.h"
#include "TmuxLayoutParser.h"
#include "TmuxPaneManager.h"
#include "TmuxPaneStateRecovery.h"
#include "TmuxResizeCoordinator.h"

#include "ViewManager.h"
#include "session/Session.h"
#include "terminalDisplay/TerminalDisplay.h"
#include "widgets/ViewContainer.h"
#include "widgets/ViewSplitter.h"

#include <QApplication>
#include <QLoggingCategory>
#include <QPointer>
#include <QTabBar>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <limits>
#include <memory>

Q_LOGGING_CATEGORY(KonsoleTmuxController, "konsole.tmux.controller", QtWarningMsg)

namespace Konsole
{

namespace
{
constexpr auto tmuxWindowIdProperty = "_kmux_tmux_window_id";
constexpr auto windowOrderSubscriptionName = "kmux-window-order";
constexpr auto restoreLaunchEnvironment = "KMUX_RESTORE_LAUNCH";
constexpr auto restoredSourceOption = "@kmux-restored-source-created";
constexpr auto restoreInProgressOption = "@kmux-restore-in-progress";

QString snapshotIdentity(const TmuxWorkspaceSnapshot &snapshot)
{
    return QString::number(snapshot.serverPid) + QLatin1Char(':') + QString::number(snapshot.sessionCreated);
}

void rememberPaneDimensions(TmuxPaneStateRecovery *recovery, const TmuxLayoutNode &node)
{
    if (node.type == TmuxLayoutNodeType::Leaf) {
        recovery->setPaneDimensions(node.paneId, node.width, node.height);
        return;
    }
    for (const TmuxLayoutNode &child : node.children) {
        rememberPaneDimensions(recovery, child);
    }
}

using BoolCallback = std::function<void(bool)>;

struct ColdRestoreOperation {
    QPointer<TmuxGateway> gateway;
    QList<TmuxWindowSnapshot> windows;
    int sessionId = -1;
    int initialWindowId = -1;
    int initialPaneId = -1;
    int position = 0;
    QMap<int, int> restoredWindowIds; // saved window index -> new @window id
    std::function<void(bool, const QString &)> finished;
};

void respawnPane(const QPointer<TmuxGateway> &gateway, int paneId, const QString &directory, BoolCallback callback)
{
    if (!gateway) {
        callback(false);
        return;
    }
    TmuxCommand command(QStringLiteral("respawn-pane"));
    command.flag(QStringLiteral("-k")).paneTarget(paneId);
    if (!directory.isEmpty()) {
        command.flag(QStringLiteral("-c")).singleQuotedArg(directory);
    }
    gateway->sendCommand(command, [gateway, paneId, directory, callback = std::move(callback)](bool success, const QString &) mutable {
        if (success || directory.isEmpty() || !gateway) {
            callback(success);
            return;
        }
        // A directory may have disappeared while the machine was off. Keep
        // restoring the workspace and fall back to the shell's default cwd.
        gateway->sendCommand(TmuxCommand(QStringLiteral("respawn-pane")).flag(QStringLiteral("-k")).paneTarget(paneId),
                             [callback = std::move(callback)](bool fallbackSuccess, const QString &) mutable {
                                 callback(fallbackSuccess);
                             });
    });
}

using CreatedPaneCallback = std::function<void(int)>;

void createPane(const QPointer<TmuxGateway> &gateway, int targetPaneId, const QString &directory, CreatedPaneCallback callback)
{
    if (!gateway) {
        callback(-1);
        return;
    }
    auto sendSplit = [gateway, targetPaneId](const QString &cwd, bool horizontal, std::function<void(int)> done) {
        TmuxCommand command(QStringLiteral("split-window"));
        command.flag(QStringLiteral("-d")).flag(QStringLiteral("-P")).format(QStringLiteral("#{pane_id}")).paneTarget(targetPaneId);
        if (horizontal) {
            command.flag(QStringLiteral("-h"));
        }
        if (!cwd.isEmpty()) {
            command.flag(QStringLiteral("-c")).singleQuotedArg(cwd);
        }
        gateway->sendCommand(command, [done = std::move(done)](bool success, const QString &response) mutable {
            const QString paneToken = response.trimmed();
            bool paneOk = false;
            const int paneId = paneToken.startsWith(QLatin1Char('%')) ? paneToken.mid(1).toInt(&paneOk) : -1;
            done(success && paneOk ? paneId : -1);
        });
    };

    // Try vertical split with cwd, then horizontal split with cwd (in case
    // pane height is already small), then fall back without cwd if the saved
    // directory disappeared while the machine was off.
    sendSplit(directory, false, [gateway, sendSplit, directory, callback](int paneId) mutable {
        if (paneId >= 0 || !gateway) {
            callback(paneId);
            return;
        }
        sendSplit(directory, true, [gateway, sendSplit, directory, callback](int hPaneId) mutable {
            if (hPaneId >= 0 || directory.isEmpty() || !gateway) {
                callback(hPaneId);
                return;
            }
            sendSplit(QString(), false, [gateway, sendSplit, callback](int fallbackV) mutable {
                if (fallbackV >= 0 || !gateway) {
                    callback(fallbackV);
                    return;
                }
                sendSplit(QString(), true, callback);
            });
        });
    });
}

using CreatedWindowCallback = std::function<void(int, int)>;

void createWindow(const QPointer<TmuxGateway> &gateway, int sessionId, const QString &name, const QString &directory, CreatedWindowCallback callback)
{
    if (!gateway) {
        callback(-1, -1);
        return;
    }
    auto send = [gateway, sessionId, name, callback](const QString &cwd, bool allowFallback) mutable {
        TmuxCommand command(QStringLiteral("new-window"));
        command.flag(QStringLiteral("-d")).flag(QStringLiteral("-P")).format(QStringLiteral("#{window_id} #{pane_id}"));
        command.sessionTarget(sessionId).flag(QStringLiteral("-n")).singleQuotedArg(name);
        if (!cwd.isEmpty()) {
            command.flag(QStringLiteral("-c")).singleQuotedArg(cwd);
        }
        gateway->sendCommand(command, [gateway, sessionId, name, cwd, allowFallback, callback](bool success, const QString &response) mutable {
            const QStringList parts = response.trimmed().split(QLatin1Char(' '), Qt::SkipEmptyParts);
            bool windowOk = false;
            bool paneOk = false;
            const int windowId = parts.size() == 2 && parts[0].startsWith(QLatin1Char('@')) ? parts[0].mid(1).toInt(&windowOk) : -1;
            const int paneId = parts.size() == 2 && parts[1].startsWith(QLatin1Char('%')) ? parts[1].mid(1).toInt(&paneOk) : -1;
            if (success && windowOk && paneOk) {
                callback(windowId, paneId);
                return;
            }
            if (allowFallback && !cwd.isEmpty() && gateway) {
                TmuxCommand fallback(QStringLiteral("new-window"));
                fallback.flag(QStringLiteral("-d")).flag(QStringLiteral("-P")).format(QStringLiteral("#{window_id} #{pane_id}"));
                fallback.sessionTarget(sessionId).flag(QStringLiteral("-n")).singleQuotedArg(name);
                gateway->sendCommand(fallback, [callback](bool fallbackSuccess, const QString &fallbackResponse) mutable {
                    const QStringList fallbackParts = fallbackResponse.trimmed().split(QLatin1Char(' '), Qt::SkipEmptyParts);
                    bool fallbackWindowOk = false;
                    bool fallbackPaneOk = false;
                    const int fallbackWindowId =
                        fallbackParts.size() == 2 && fallbackParts[0].startsWith(QLatin1Char('@')) ? fallbackParts[0].mid(1).toInt(&fallbackWindowOk) : -1;
                    const int fallbackPaneId =
                        fallbackParts.size() == 2 && fallbackParts[1].startsWith(QLatin1Char('%')) ? fallbackParts[1].mid(1).toInt(&fallbackPaneOk) : -1;
                    callback(fallbackSuccess && fallbackWindowOk ? fallbackWindowId : -1, fallbackSuccess && fallbackPaneOk ? fallbackPaneId : -1);
                });
                return;
            }
            callback(-1, -1);
        });
    };
    send(directory, true);
}

void restoreNextWindow(const std::shared_ptr<ColdRestoreOperation> &operation);

void finishRestoringWindow(const std::shared_ptr<ColdRestoreOperation> &operation,
                           const TmuxWindowSnapshot &savedWindow,
                           int windowId,
                           const QList<int> &newPaneIds)
{
    if (!operation->gateway) {
        operation->finished(false, QStringLiteral("the tmux connection closed during workspace restore"));
        return;
    }

    const auto remappedLayout = TmuxWorkspaceSnapshot::remapLayout(savedWindow, newPaneIds);
    auto continueRestore = [operation, savedWindow, windowId, newPaneIds]() {
        operation->restoredWindowIds.insert(savedWindow.index, windowId);
        int activePanePosition = -1;
        for (int i = 0; i < savedWindow.panes.size(); ++i) {
            if (savedWindow.panes.at(i).active) {
                activePanePosition = i;
                break;
            }
        }
        if (activePanePosition >= 0 && activePanePosition < newPaneIds.size() && operation->gateway) {
            operation->gateway->sendCommand(TmuxCommand(QStringLiteral("select-pane")).paneTarget(newPaneIds.at(activePanePosition)));
        }
        ++operation->position;
        restoreNextWindow(operation);
    };

    if (!remappedLayout.has_value()) {
        continueRestore();
        return;
    }
    operation->gateway->sendCommand(TmuxCommand(QStringLiteral("select-layout")).windowTarget(windowId).singleQuotedArg(remappedLayout.value()),
                                    [continueRestore = std::move(continueRestore)](bool, const QString &) mutable {
                                        // A saved cell geometry may no longer fit the display. The
                                        // panes still exist, so keep the safe shell fallback even if
                                        // tmux rejects the exact old proportions.
                                        continueRestore();
                                    });
}

void addRestoredPanes(const std::shared_ptr<ColdRestoreOperation> &operation,
                      const TmuxWindowSnapshot &savedWindow,
                      int windowId,
                      const std::shared_ptr<QList<int>> &newPaneIds,
                      int nextPane)
{
    if (nextPane >= savedWindow.panes.size()) {
        finishRestoringWindow(operation, savedWindow, windowId, *newPaneIds);
        return;
    }
    createPane(operation->gateway,
               newPaneIds->first(),
               savedWindow.panes.at(nextPane).workingDirectory,
               [operation, savedWindow, windowId, newPaneIds, nextPane](int paneId) {
                   if (paneId < 0) {
                       operation->finished(false, QStringLiteral("could not recreate all panes in tmux window %1").arg(savedWindow.name));
                       return;
                   }
                   newPaneIds->append(paneId);
                   if (nextPane + 1 < savedWindow.panes.size() && operation->gateway) {
                       // Rebalance into a tiled grid between splits so restoring
                       // windows with 5+ panes at tmux's default 80x24 never hits
                       // "create pane failed: pane too small".
                       operation->gateway->sendCommand(TmuxCommand(QStringLiteral("select-layout")).windowTarget(windowId).arg(QStringLiteral("tiled")),
                                                       [operation, savedWindow, windowId, newPaneIds, nextPane](bool, const QString &) {
                                                           addRestoredPanes(operation, savedWindow, windowId, newPaneIds, nextPane + 1);
                                                       });
                       return;
                   }
                   addRestoredPanes(operation, savedWindow, windowId, newPaneIds, nextPane + 1);
               });
}

void restoreWindowContents(const std::shared_ptr<ColdRestoreOperation> &operation,
                           const TmuxWindowSnapshot &savedWindow,
                           int windowId,
                           int firstPaneId,
                           bool renameWindow)
{
    if (!operation->gateway) {
        operation->finished(false, QStringLiteral("the tmux connection closed during workspace restore"));
        return;
    }
    auto startPanes = [operation, savedWindow, windowId, firstPaneId]() {
        respawnPane(operation->gateway, firstPaneId, savedWindow.panes.first().workingDirectory, [operation, savedWindow, windowId, firstPaneId](bool success) {
            if (!success) {
                operation->finished(false, QStringLiteral("could not restart the restored shell in tmux window %1").arg(savedWindow.name));
                return;
            }
            auto paneIds = std::make_shared<QList<int>>();
            paneIds->append(firstPaneId);
            addRestoredPanes(operation, savedWindow, windowId, paneIds, 1);
        });
    };

    if (!renameWindow) {
        startPanes();
        return;
    }
    operation->gateway->sendCommand(
        TmuxCommand(QStringLiteral("rename-window")).windowTarget(windowId).flag(QStringLiteral("--")).singleQuotedArg(savedWindow.name),
        [startPanes = std::move(startPanes)](bool, const QString &) mutable {
            startPanes();
        });
}

void restoreNextWindow(const std::shared_ptr<ColdRestoreOperation> &operation)
{
    if (operation->position >= operation->windows.size()) {
        int activeWindowId = -1;
        for (const TmuxWindowSnapshot &window : operation->windows) {
            if (window.active) {
                activeWindowId = operation->restoredWindowIds.value(window.index, -1);
                break;
            }
        }
        if (activeWindowId >= 0 && operation->gateway) {
            operation->gateway->sendCommand(TmuxCommand(QStringLiteral("select-window")).windowTarget(activeWindowId), [operation](bool, const QString &) {
                operation->finished(true, QString());
            });
        } else {
            operation->finished(true, QString());
        }
        return;
    }

    const TmuxWindowSnapshot savedWindow = operation->windows.at(operation->position);
    if (operation->position == 0) {
        restoreWindowContents(operation, savedWindow, operation->initialWindowId, operation->initialPaneId, true);
        return;
    }
    createWindow(operation->gateway,
                 operation->sessionId,
                 savedWindow.name,
                 savedWindow.panes.first().workingDirectory,
                 [operation, savedWindow](int windowId, int paneId) {
                     if (windowId < 0 || paneId < 0) {
                         operation->finished(false, QStringLiteral("could not recreate tmux window %1").arg(savedWindow.name));
                         return;
                     }
                     restoreWindowContents(operation, savedWindow, windowId, paneId, false);
                 });
}
}

TmuxController::TmuxController(TmuxGateway *gateway, ViewManager *viewManager, QObject *parent)
    : QObject(parent)
    , _gateway(gateway)
    , _viewManager(viewManager)
    , _paneManager(new TmuxPaneManager(gateway, this))
    , _layoutManager(new TmuxLayoutManager(_paneManager, viewManager, this))
    , _resizeCoordinator(new TmuxResizeCoordinator(gateway, this, _paneManager, _layoutManager, viewManager, this))
    , _stateRecovery(new TmuxPaneStateRecovery(gateway, _paneManager, this))
{
    connectGatewaySignals();
    // tmux pauses a pane (control-mode flow control) when our client falls more
    // than pause-after seconds behind — e.g. the laptop slept over --rsh. We
    // resume it and resync its contents (see onPanePaused). %continue then
    // arrives once tmux resumes; it needs no action of its own.
    // tmux broadcasts pane mode changes without identifying the client that
    // entered the mode. Refresh the mode state as seen by this control client,
    // but do not assume the transition originated in kmux or open client-local
    // UI such as the tree switcher for it.
    // Unsuppress output when pane state recovery completes
    connect(_stateRecovery, &TmuxPaneStateRecovery::paneRecoveryComplete, _paneManager, &TmuxPaneManager::completePaneRecovery);
    connect(_paneManager, &TmuxPaneManager::copyModeFinished, this, [this](int paneId) {
        const int windowId = windowIdForPane(paneId);
        if (windowId >= 0) {
            _stateRecovery->queryPaneStates(windowId);
        }
        _stateRecovery->capturePaneHistory(paneId);
    });

    // Pane view size changes → resize coordinator
    connect(_paneManager, &TmuxPaneManager::paneViewSizeChanged, this, [this]() {
        _resizeCoordinator->onPaneViewSizeChanged(shouldSuppressResize());
    });

    // Splitter drag state management
    connect(_layoutManager, &TmuxLayoutManager::splitterDragStarted, this, [this]() {
        qCDebug(KonsoleTmuxController) << "splitterDragStarted signal received";
        setState(State::Dragging);
    });
    connect(_layoutManager, &TmuxLayoutManager::splitterDragFinished, this, [this]() {
        qCDebug(KonsoleTmuxController) << "splitterDragFinished signal received";
        setState(State::Idle);
    });

    // Splitter moved → send per-pane resize commands
    connect(_layoutManager, &TmuxLayoutManager::splitterMoved, _resizeCoordinator, &TmuxResizeCoordinator::onSplitterMoved);

    // Periodic pane title refresh
    _paneTitleTimer = new QTimer(this);
    _paneTitleTimer->setInterval(2000);
    connect(_paneTitleTimer, &QTimer::timeout, this, &TmuxController::refreshPaneTitles);

    _workspaceSnapshotTimer = new QTimer(this);
    _workspaceSnapshotTimer->setSingleShot(true);
    connect(_workspaceSnapshotTimer, &QTimer::timeout, this, &TmuxController::sendWorkspaceSnapshotQuery);
    connect(_paneManager, &TmuxPaneManager::paneDirectoriesChanged, this, &TmuxController::refreshWorkspaceSnapshot);

    _tabOrderReconcileTimer = new QTimer(this);
    _tabOrderReconcileTimer->setSingleShot(true);
    connect(_tabOrderReconcileTimer, &QTimer::timeout, this, &TmuxController::reconcileTabOrder);

    _tabOrderSyncTimer = new QTimer(this);
    _tabOrderSyncTimer->setSingleShot(true);
    _tabOrderSyncTimer->setInterval(100);
    connect(_tabOrderSyncTimer, &QTimer::timeout, this, &TmuxController::syncTmuxOrderFromTabs);

    if (auto *container = _viewManager->activeContainer()) {
        connect(container->tabBar(), &QTabBar::tabMoved, this, &TmuxController::onTabMoved);
        connect(container, &TabbedViewContainer::viewRemoved, this, &TmuxController::rebuildWindowToTabIndex);
    }
}

TmuxController::~TmuxController()
{
    _paneManager->destroyAllPaneSessions();
}

void TmuxController::connectGatewaySignals()
{
    if (_gateway == nullptr) {
        return;
    }
    connect(_gateway, &TmuxGateway::outputReceived, _paneManager, &TmuxPaneManager::deliverOutput);
    connect(_gateway, &TmuxGateway::layoutChanged, this, &TmuxController::onLayoutChanged);
    connect(_gateway, &TmuxGateway::windowAdded, this, &TmuxController::onWindowAdded);
    connect(_gateway, &TmuxGateway::windowClosed, this, &TmuxController::onWindowClosed);
    connect(_gateway, &TmuxGateway::windowRenamed, this, &TmuxController::onWindowRenamed);
    connect(_gateway, &TmuxGateway::windowPaneChanged, this, &TmuxController::onWindowPaneChanged);
    connect(_gateway, &TmuxGateway::sessionChanged, this, &TmuxController::onSessionChanged);
    connect(_gateway, &TmuxGateway::sessionWindowChanged, this, &TmuxController::onSessionWindowChanged);
    connect(_gateway, &TmuxGateway::subscriptionChanged, this, &TmuxController::onSubscriptionChanged);
    connect(_gateway, &TmuxGateway::exitReceived, this, &TmuxController::onExit);
    connect(_gateway, &TmuxGateway::panePaused, this, &TmuxController::onPanePaused);
    // Structural notifications cover snapshot fields; cwd changes are detected
    // by the existing metadata poll. Coalesce bursts and outstanding queries.
    connect(_gateway, &TmuxGateway::layoutChanged, this, &TmuxController::refreshWorkspaceSnapshot);
    connect(_gateway, &TmuxGateway::windowAdded, this, &TmuxController::refreshWorkspaceSnapshot);
    connect(_gateway, &TmuxGateway::windowClosed, this, &TmuxController::refreshWorkspaceSnapshot);
    connect(_gateway, &TmuxGateway::windowRenamed, this, &TmuxController::refreshWorkspaceSnapshot);
    connect(_gateway, &TmuxGateway::windowPaneChanged, this, &TmuxController::refreshWorkspaceSnapshot);
    connect(_gateway, &TmuxGateway::sessionRenamed, this, &TmuxController::refreshWorkspaceSnapshot);
    connect(_gateway, &TmuxGateway::sessionWindowChanged, this, &TmuxController::refreshWorkspaceSnapshot);
    connect(_gateway, &TmuxGateway::subscriptionChanged, this, &TmuxController::refreshWorkspaceSnapshot);
    connect(_gateway, &TmuxGateway::paneModeChanged, this, [this](int paneId) {
        _paneManager->invalidatePaneMode(paneId);
        _paneManager->queryPaneTitleInfo();
    });
}

void TmuxController::enterCopyMode()
{
    if (_activePaneId >= 0) {
        _paneManager->enterCopyMode(_activePaneId);
    }
}

void TmuxController::executePrefixCommand(const QString &command)
{
    if (_activePaneId >= 0 && command.trimmed() == QLatin1String("send-prefix")) {
        _paneManager->sendPrefix(_activePaneId);
        return;
    }
    if (_activePaneId >= 0) {
        _paneManager->invalidatePaneMode(_activePaneId);
    }
    if (!_gateway) {
        return;
    }
    _gateway->sendCommand(TmuxCommand(command), [this](bool, const QString &) {
        _paneManager->queryPaneTitleInfo();
    });
}

void TmuxController::rebindGateway(TmuxGateway *gateway)
{
    resetWorkspaceSnapshotQuery();
    if (_gateway != nullptr) {
        disconnect(_gateway, nullptr, this, nullptr);
        disconnect(_gateway, nullptr, _paneManager, nullptr);
    }
    _gateway = gateway;
    if (!_controlClientName.isEmpty()) {
        _staleControlClientName = _controlClientName;
        _controlClientName.clear();
    }
    _controlClientQueryStarted = false;
    _staleControlClientHandled = false;
    _windowsInitializedAfterRebind = false;
    _reconnectSizingPending = true;
    _paneManager->setGateway(gateway);
    _resizeCoordinator->setGateway(gateway);
    _stateRecovery->setGateway(gateway);
    _stateRecovery->clear();
    _flowControlEnabled = false;
    _pausedOutputPanes.clear();
    _windowIndexSubscriptionEnabled = false;
    _explicitDetach = false;
    _tabOrderSyncInFlight = false;
    _tabOrderDirty = false;
    connectGatewaySignals();
}

bool TmuxController::explicitDetach() const
{
    return _explicitDetach;
}

void TmuxController::clearExplicitDetach()
{
    _explicitDetach = false;
}

int TmuxController::restrictedWindowId() const
{
    return _restrictedWindowId;
}

namespace
{
TmuxFormatSpec listWindowsFormatSpec()
{
    return TmuxFormatSpec({
        QStringLiteral("window_id"),
        QStringLiteral("window_index"),
        QStringLiteral("window_name"),
        QStringLiteral("window_layout"),
        QStringLiteral("window_visible_layout"),
        QStringLiteral("window_zoomed_flag"),
    });
}
} // namespace

void TmuxController::initialize()
{
    if (!_gateway) {
        return;
    }
    resetWorkspaceSnapshotQuery();
    setState(State::Initializing);

    identifyControlClient();

    // Opt into control-mode flow control before anything else, so a stalled or
    // suspended client can't wedge the server (see enableFlowControl).
    enableFlowControl();
    enableWindowIndexSubscription();

    const TmuxFormatSpec windowsSpec = listWindowsFormatSpec();
    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-windows")).format(windowsSpec), [this, windowsSpec](bool success, const QString &response) {
        handleListWindowsResponse(success, response, windowsSpec);
    });

    // Determine the currently active pane — tmux doesn't send an initial
    // %window-pane-changed on attach, so we have to ask. Scope to *our*
    // session: `list-panes -a` orders sessions in lex name order and the
    // first `pane_active && window_active` row would otherwise land us on a
    // pane belonging to a sibling session (silently splitting the wrong
    // session when the user invokes split-view right after switch-client).
    //
    // Skip when _sessionId is still -1 — the first initialize() call fires
    // on the gateway's ready() (first %begin), which arrives before tmux
    // sends %session-changed. A second initialize() runs from
    // onSessionChanged() once the id is known and will issue this query.
    if (_sessionId < 0) {
        queryPrefixBindings();
        return;
    }
    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-panes"))
                              .flag(QStringLiteral("-s"))
                              .sessionTarget(_sessionId)
                              .format(QStringLiteral("#{pane_id} #{pane_active} #{window_active} #{window_id}")),
                          [this](bool success, const QString &response) {
                              if (!success)
                                  return;
                              // Find the active pane. Never pick a pane in a
                              // window filtered out by _restrictedWindowId or
                              // _hiddenWindows.
                              const QStringList lines = response.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
                              int fallbackPaneId = -1;
                              int fallbackWinId = -1;
                              for (const QString &line : lines) {
                                  const QStringList parts = line.split(QLatin1Char(' '));
                                  if (parts.size() < 4)
                                      continue;
                                  bool paneActive = parts[1].toInt() != 0;
                                  bool windowActive = parts[2].toInt() != 0;
                                  int winId = parts[3].startsWith(QLatin1Char('@')) ? parts[3].mid(1).toInt() : -1;
                                  if (!shouldShowWindow(winId)) {
                                      continue;
                                  }

                                  QString paneStr = parts[0];
                                  if (!paneStr.startsWith(QLatin1Char('%'))) {
                                      continue;
                                  }
                                  const int paneId = paneStr.mid(1).toInt();
                                  if (paneActive && fallbackPaneId < 0) {
                                      fallbackPaneId = paneId;
                                      fallbackWinId = winId;
                                  }

                                  bool matches = (_restrictedWindowId >= 0) ? (paneActive && winId == _restrictedWindowId) : (paneActive && windowActive);
                                  if (matches) {
                                      _activePaneId = paneId;
                                      const int tabIndex = tabIndexForWindow(winId);
                                      if (auto *container = _viewManager->activeContainer(); container && tabIndex >= 0) {
                                          container->setCurrentIndex(tabIndex, Qt::OtherFocusReason);
                                          focusPane(_activePaneId);
                                      }
                                      return;
                                  }
                              }
                              if (fallbackPaneId >= 0) {
                                  _activePaneId = fallbackPaneId;
                                  const int tabIndex = tabIndexForWindow(fallbackWinId);
                                  if (auto *container = _viewManager->activeContainer(); container && tabIndex >= 0) {
                                      container->setCurrentIndex(tabIndex, Qt::OtherFocusReason);
                                      focusPane(_activePaneId);
                                  }
                              }
                          });

    queryPrefixBindings();
}

void TmuxController::identifyControlClient()
{
    if (_controlClientQueryStarted || !_gateway) {
        return;
    }
    _controlClientQueryStarted = true;
    _gateway->sendCommand(TmuxCommand(QStringLiteral("display-message")).flag(QStringLiteral("-p")).singleQuotedArg(QStringLiteral("#{client_name}")),
                          [this](bool success, const QString &response) {
                              const QString currentClientName = response.trimmed();
                              if (!success || currentClientName.isEmpty()) {
                                  _staleControlClientHandled = true;
                                  maybeReplayClientSizes();
                                  return;
                              }

                              _controlClientName = currentClientName;
                              const QString staleClientName = _staleControlClientName;
                              _staleControlClientName.clear();
                              if (staleClientName.isEmpty() || staleClientName == currentClientName || !_gateway) {
                                  _staleControlClientHandled = true;
                                  maybeReplayClientSizes();
                                  return;
                              }

                              // An ssh transport may disappear without closing
                              // the remote tmux -C process. Its per-window -C
                              // sizes continue clamping every replacement
                              // client, so detach exactly this controller's
                              // predecessor before replaying geometry.
                              _gateway->sendCommand(TmuxCommand(QStringLiteral("detach-client")).flag(QStringLiteral("-t")).arg(staleClientName),
                                                    [this, staleClientName](bool detached, const QString &) {
                                                        qCDebug(KonsoleTmuxController)
                                                            << "reconnect predecessor" << staleClientName << (detached ? "detached" : "already absent");
                                                        _staleControlClientHandled = true;
                                                        maybeReplayClientSizes();
                                                    });
                          });
}

void TmuxController::maybeReplayClientSizes()
{
    if (!_reconnectSizingPending || !_staleControlClientHandled || !_windowsInitializedAfterRebind) {
        return;
    }
    _reconnectSizingPending = false;
    _resizeCoordinator->replayClientSizesIfNeeded();
}

TmuxGateway *TmuxController::gateway() const
{
    return _gateway;
}

void TmuxController::requestNewWindow(const QString &directory, NewWindowPlacement placement)
{
    requestNewWindow(directory, nullptr, placement);
}

void TmuxController::requestNewWindow(const QString &directory, NewWindowCallback callback, NewWindowPlacement placement)
{
    if (!_gateway) {
        if (callback) {
            callback(-1);
        }
        return;
    }
    TmuxCommand cmd(QStringLiteral("new-window"));
    // kmux keeps its tmux tabs in tmux window-index order. Anchor the new
    // window explicitly so tmux cannot reuse an earlier numeric gap and move
    // the resulting tab away from the position selected in Konsole's settings.
    auto *container = _viewManager->activeContainer();
    int targetWindowId = -1;
    if (container) {
        if (placement == NewWindowPlacement::AfterCurrent) {
            targetWindowId = windowIdAtTabIndex(container->currentIndex());
        } else {
            for (int tabIndex = container->count() - 1; tabIndex >= 0; --tabIndex) {
                targetWindowId = windowIdAtTabIndex(tabIndex);
                if (targetWindowId >= 0) {
                    break;
                }
            }
        }
    }
    if (targetWindowId >= 0) {
        cmd.flag(QStringLiteral("-a")).windowTarget(targetWindowId);
    }
    if (!directory.isEmpty()) {
        cmd.flag(QStringLiteral("-c")).singleQuotedArg(directory);
    }
    if (!callback) {
        _gateway->sendCommand(cmd);
        return;
    }
    cmd.flag(QStringLiteral("-P")).format(QStringLiteral("#{window_id}"));
    _gateway->sendCommand(cmd, [cb = std::move(callback)](bool success, const QString &response) {
        if (!success) {
            cb(-1);
            return;
        }
        const QString trimmed = response.trimmed();
        if (!trimmed.startsWith(QLatin1Char('@'))) {
            cb(-1);
            return;
        }
        bool ok = false;
        int windowId = trimmed.mid(1).toInt(&ok);
        cb(ok ? windowId : -1);
    });
}

void TmuxController::requestNewSession(NewSessionCallback callback)
{
    if (!_gateway) {
        if (callback) {
            callback(-1);
        }
        return;
    }
    TmuxCommand cmd(QStringLiteral("new-session"));
    cmd.flag(QStringLiteral("-d")).flag(QStringLiteral("-P")).format(QStringLiteral("#{session_id}"));
    _gateway->sendCommand(cmd, [this, cb = std::move(callback)](bool success, const QString &response) {
        int newSessionId = -1;
        if (success) {
            const QString trimmed = response.trimmed();
            if (trimmed.startsWith(QLatin1Char('$'))) {
                bool ok = false;
                int id = trimmed.mid(1).toInt(&ok);
                if (ok) {
                    newSessionId = id;
                }
            }
        }
        if (newSessionId >= 0) {
            requestSwitchSession(newSessionId);
        }
        if (cb) {
            cb(newSessionId);
        }
    });
}

void TmuxController::requestSplitPane(int paneId, Qt::Orientation orientation, const QString &directory)
{
    if (!_gateway) {
        return;
    }
    QString direction = (orientation == Qt::Horizontal) ? QStringLiteral("-h") : QStringLiteral("-v");
    TmuxCommand cmd(QStringLiteral("split-window"));
    cmd.flag(direction).paneTarget(paneId);
    if (!directory.isEmpty()) {
        cmd.flag(QStringLiteral("-c")).singleQuotedArg(directory);
    }
    _gateway->sendCommand(cmd);
}

void TmuxController::requestClosePane(int paneId)
{
    if (!_gateway) {
        return;
    }
    _gateway->sendCommand(TmuxCommand(QStringLiteral("kill-pane")).paneTarget(paneId));
}

void TmuxController::requestCloseWindow(int windowId)
{
    if (!_gateway) {
        return;
    }
    _gateway->sendCommand(TmuxCommand(QStringLiteral("kill-window")).windowTarget(windowId));
}

void TmuxController::requestSwapPane(int srcPaneId, int dstPaneId)
{
    if (!_gateway) {
        return;
    }
    _gateway->sendCommand(TmuxCommand(QStringLiteral("swap-pane")).paneSource(srcPaneId).paneTarget(dstPaneId));
}

void TmuxController::requestMovePane(int srcPaneId, int dstPaneId, Qt::Orientation orientation, bool before)
{
    if (!_gateway) {
        return;
    }
    TmuxCommand cmd(QStringLiteral("move-pane"));
    cmd.paneSource(srcPaneId).paneTarget(dstPaneId);
    if (orientation == Qt::Horizontal) {
        cmd.flag(QStringLiteral("-h"));
    }
    if (before) {
        cmd.flag(QStringLiteral("-b"));
    }
    _gateway->sendCommand(cmd);
}

void TmuxController::requestClearHistory(Session *session)
{
    if (!_gateway) {
        return;
    }
    int paneId = _paneManager->paneIdForSession(session);
    if (paneId >= 0) {
        _gateway->sendCommand(TmuxCommand(QStringLiteral("clear-history")).paneTarget(paneId));
    }
}

void TmuxController::requestClearHistoryAndReset(Session *session)
{
    if (!_gateway) {
        return;
    }
    int paneId = _paneManager->paneIdForSession(session);
    if (paneId >= 0) {
        // send-keys -R resets terminal state and C-l clears the visible screen,
        // then clear-history removes the scrollback that was pushed off-screen.
        _gateway->sendCommand(TmuxCommand(QStringLiteral("send-keys")).flag(QStringLiteral("-R")).paneTarget(paneId).arg(QStringLiteral("C-l")));
        _gateway->sendCommand(TmuxCommand(QStringLiteral("clear-history")).paneTarget(paneId));
    }
}

void TmuxController::requestToggleZoomPane(int paneId)
{
    if (!_gateway) {
        return;
    }
    _gateway->sendCommand(TmuxCommand(QStringLiteral("resize-pane")).flag(QStringLiteral("-Z")).paneTarget(paneId));
}

void TmuxController::requestBreakPane(int paneId)
{
    if (!_gateway) {
        return;
    }
    _gateway->sendCommand(TmuxCommand(QStringLiteral("break-pane")).paneSource(paneId));
}

void TmuxController::requestDetach()
{
    _explicitDetach = true;
    if (_gateway) {
        _gateway->detach();
    }
}

void TmuxController::requestSelectWindow(int windowId)
{
    if (!_gateway) {
        return;
    }
    qCDebug(KonsoleTmuxController) << "[tree-switcher] requestSelectWindow @" << windowId;
    _gateway->sendCommand(TmuxCommand(QStringLiteral("select-window")).windowTarget(windowId));
}

void TmuxController::requestSelectPane(int paneId)
{
    if (!_gateway) {
        return;
    }
    _gateway->sendCommand(TmuxCommand(QStringLiteral("select-pane")).paneTarget(paneId));
    // Update our cached active-pane id synchronously only when the pane belongs
    // to a window shown by this controller (or isn't mapped yet). Targeting a
    // hidden window's pane on a restricted controller would misdirect splits
    // and send-prefix to an invisible pane.
    const int winId = windowIdForPane(paneId);
    if (winId < 0 || shouldShowWindow(winId)) {
        _activePaneId = paneId;
    }
}

void TmuxController::requestSwitchSession(int sessionId)
{
    if (!_gateway) {
        return;
    }
    _gateway->sendCommand(TmuxCommand(QStringLiteral("switch-client")).sessionTarget(sessionId));
}

void TmuxController::queryTree(TreeCallback callback)
{
    if (!_gateway) {
        callback({}, {});
        return;
    }
    // Per-call boundary keeps user-controlled fields (session/window names,
    // pane titles) from shifting the schema if they happen to contain a tab
    // or newline byte.
    TmuxFormatSpec spec({
        QStringLiteral("session_id"),
        QStringLiteral("session_name"),
        QStringLiteral("session_attached"),
        QStringLiteral("window_id"),
        QStringLiteral("window_name"),
        QStringLiteral("window_flags"),
        QStringLiteral("window_active"),
        QStringLiteral("pane_id"),
        QStringLiteral("pane_title"),
        QStringLiteral("pane_current_command"),
        QStringLiteral("pane_active"),
        // `host_short` is the same on every row (server-local); we read it
        // off the first row and pass it back through the callback.
        QStringLiteral("host_short"),
    });
    int currentSessionId = _sessionId;
    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-panes")).allSessions().format(spec),
                          [callback, currentSessionId, spec](bool success, const QString &response) {
                              QList<SessionDescriptor> sessions;
                              QString hostShort;
                              if (!success) {
                                  callback(sessions, hostShort);
                                  return;
                              }
                              QMap<int, int> sessionIndex; // sessionId -> idx in sessions
                              QMap<QPair<int, int>, int> windowIndex; // (sessionId, windowId) -> idx in that session's windows
                              for (const auto &row : spec.parseRows(response)) {
                                  int sessionId = row.value(QStringLiteral("session_id")).mid(1).toInt(); // strip $
                                  QString sessionName = row.value(QStringLiteral("session_name"));
                                  bool sessionAttached = row.value(QStringLiteral("session_attached")).toInt() != 0;
                                  int windowId = row.value(QStringLiteral("window_id")).mid(1).toInt(); // strip @
                                  QString windowName = row.value(QStringLiteral("window_name"));
                                  QString windowFlags = row.value(QStringLiteral("window_flags"));
                                  bool windowActive = row.value(QStringLiteral("window_active")).toInt() != 0;
                                  int paneId = row.value(QStringLiteral("pane_id")).mid(1).toInt(); // strip %
                                  QString paneTitle = row.value(QStringLiteral("pane_title"));
                                  QString paneCommand = row.value(QStringLiteral("pane_current_command"));
                                  bool paneActive = row.value(QStringLiteral("pane_active")).toInt() != 0;
                                  if (hostShort.isEmpty()) {
                                      hostShort = row.value(QStringLiteral("host_short"));
                                  }

                                  if (!sessionIndex.contains(sessionId)) {
                                      SessionDescriptor s;
                                      s.sessionId = sessionId;
                                      s.name = sessionName;
                                      s.active = (currentSessionId >= 0) ? (sessionId == currentSessionId) : sessionAttached;
                                      sessionIndex[sessionId] = sessions.size();
                                      sessions.append(s);
                                  }
                                  SessionDescriptor &s = sessions[sessionIndex[sessionId]];

                                  auto wKey = qMakePair(sessionId, windowId);
                                  if (!windowIndex.contains(wKey)) {
                                      WindowDescriptor w;
                                      w.windowId = windowId;
                                      w.name = windowName;
                                      w.flags = windowFlags;
                                      w.active = windowActive;
                                      windowIndex[wKey] = s.windows.size();
                                      s.windows.append(w);
                                  }
                                  WindowDescriptor &w = s.windows[windowIndex[wKey]];

                                  PaneDescriptor p;
                                  p.paneId = paneId;
                                  p.title = paneTitle;
                                  p.command = paneCommand;
                                  p.active = paneActive;
                                  w.panes.append(p);
                              }
                              callback(sessions, hostShort);
                          });
}

bool TmuxController::hasPane(int paneId) const
{
    return _paneManager->hasPane(paneId);
}

int TmuxController::activePaneId() const
{
    return _activePaneId;
}

int TmuxController::paneIdForSession(Session *session) const
{
    return _paneManager->paneIdForSession(session);
}

void TmuxController::enableFlowControl()
{
    if (_flowControlEnabled || !_gateway) {
        return;
    }

    // Seconds a pane may fall behind in control mode before tmux pauses it (and
    // notifies us with %pause). Without this flag tmux has no way to shed a
    // backlog when our client stops reading — e.g. the laptop suspends over
    // --rsh — and instead buffers pane output unbounded (ballooning the server
    // toward OOM) or stops reading the pane's pty (freezing the app in it).
    // Overridable via KMUX_PAUSE_AFTER (mainly to let tests force a tight bound);
    // a value <= 0 disables flow control entirely — an escape hatch, and the way
    // the regression test exercises the pre-fix behaviour.
    int pauseAfter = 5;
    if (qEnvironmentVariableIsSet("KMUX_PAUSE_AFTER")) {
        bool ok = false;
        const int v = qEnvironmentVariableIntValue("KMUX_PAUSE_AFTER", &ok);
        if (ok) {
            pauseAfter = v;
        }
    }
    if (pauseAfter <= 0) {
        return;
    }
    _flowControlEnabled = true;
    _gateway->sendCommand(TmuxCommand(QStringLiteral("refresh-client"))
                              .flag(QStringLiteral("-f"))
                              .arg(QStringLiteral("pause-after=%1").arg(pauseAfter)));
}

void TmuxController::enableWindowIndexSubscription()
{
    if (_windowIndexSubscriptionEnabled || !_gateway) {
        return;
    }
    _windowIndexSubscriptionEnabled = true;

    // A window index belongs to the window's link in the attached session,
    // not to the globally stable @window_id. The all-windows control-mode
    // subscription reports the session, window ID, and index whenever the
    // index changes, including changes made by another tmux client.
    _gateway->sendCommand(TmuxCommand(QStringLiteral("refresh-client"))
                              .flag(QStringLiteral("-B"))
                              .singleQuotedArg(QStringLiteral("%1:@*:#{window_index}").arg(QLatin1String(windowOrderSubscriptionName))));
}

void TmuxController::pauseUnownedPane(int paneId)
{
    if (_pausedOutputPanes.contains(paneId) || !_gateway) {
        return;
    }
    _pausedOutputPanes.insert(paneId);
    // Pause drops this client's copy while tmux keeps the pane's screen and
    // history. Turning output off instead can backpressure the program when
    // its last displaying client disconnects.
    _gateway->sendCommand(TmuxCommand(QStringLiteral("refresh-client"))
                              .flag(QStringLiteral("-A"))
                              .singleQuotedArg(QLatin1Char('%') + QString::number(paneId) + QStringLiteral(":pause")));
}

void TmuxController::onPanePaused(int paneId)
{
    // tmux paused this pane because our control client fell more than
    // pause-after seconds behind — typically the machine suspended (laptop sleep
    // over --rsh) or the link stalled. Output produced while paused is dropped
    // by the server, so by the time we read this %pause we have drained
    // everything up to the pause point and the link is healthy again. Resume the
    // pane and resync its current contents: a bare resumed stream would
    // otherwise paint onto a screen missing whatever was dropped.
    if (_pausedOutputPanes.contains(paneId) || !_paneManager->hasPane(paneId) || !_gateway) {
        return;
    }
    const int windowId = windowIdForPane(paneId);

    // Drop live output locally until the capture-pane snapshot is injected, so
    // the resumed stream can't interleave with the resync. paneRecoveryComplete
    // unsuppresses (wired in the constructor).
    _paneManager->suppressOutput(paneId);
    _gateway->sendCommand(TmuxCommand(QStringLiteral("refresh-client"))
                              .flag(QStringLiteral("-A"))
                              .singleQuotedArg(QLatin1Char('%') + QString::number(paneId) + QStringLiteral(":continue")));
    if (windowId >= 0) {
        _stateRecovery->queryPaneStates(windowId);
    }
    _stateRecovery->capturePaneHistory(paneId);
}

int TmuxController::windowIdForPane(int paneId) const
{
    for (auto it = _windowPanes.constBegin(); it != _windowPanes.constEnd(); ++it) {
        if (it.value().contains(paneId)) {
            return it.key();
        }
    }
    return -1;
}

int TmuxController::windowCount() const
{
    return _windowToTabIndex.size();
}

int TmuxController::paneCountForWindow(int windowId) const
{
    return _windowPanes.value(windowId).size();
}

QList<int> TmuxController::panesForWindow(int windowId) const
{
    return _windowPanes.value(windowId);
}

Session *TmuxController::sessionForPane(int paneId) const
{
    return _paneManager->sessionForPane(paneId);
}

int TmuxController::sessionId() const
{
    return _sessionId;
}

QString TmuxController::sessionName() const
{
    return _sessionName;
}

const QMap<int, int> &TmuxController::windowToTabIndex() const
{
    return _windowToTabIndex;
}

TmuxWorkspaceSnapshot TmuxController::workspaceSnapshot() const
{
    return _workspaceSnapshot;
}

QList<int> TmuxController::visibleWindowIndexes() const
{
    QList<int> indexes;
    for (auto it = _windowToTabIndex.constBegin(); it != _windowToTabIndex.constEnd(); ++it) {
        const auto indexIt = _windowIndexes.constFind(it.key());
        if (indexIt != _windowIndexes.constEnd()) {
            indexes.append(indexIt.value());
        }
    }
    std::sort(indexes.begin(), indexes.end());
    indexes.erase(std::unique(indexes.begin(), indexes.end()), indexes.end());
    return indexes;
}

int TmuxController::activeWindowIndex() const
{
    auto *container = _viewManager->activeContainer();
    if (!container) {
        return -1;
    }
    return _windowIndexes.value(windowIdAtTabIndex(container->currentIndex()), -1);
}

void TmuxController::restrictToWindowIndexes(const QList<int> &indexes)
{
    if (indexes.isEmpty()) {
        return;
    }
    const QSet<int> allowedIndexes(indexes.cbegin(), indexes.cend());
    const QList<int> visibleWindowIds = _windowToTabIndex.keys();
    QList<int> toHide;
    for (int windowId : visibleWindowIds) {
        bool allowed = allowedIndexes.contains(_windowIndexes.value(windowId, -1));
        if (!_restoredWindowIds.isEmpty()) {
            allowed = false;
            for (int savedIndex : allowedIndexes) {
                if (_restoredWindowIds.value(savedIndex, -1) == windowId) {
                    allowed = true;
                    break;
                }
            }
        }
        if (!allowed) {
            toHide.append(windowId);
        }
    }
    // Never hide every visible window — doing so empties the ViewManager and
    // closes the MainWindow (e.g., if a detached window's saved index was closed
    // externally before warm reattach).
    if (toHide.size() >= visibleWindowIds.size()) {
        return;
    }
    for (int windowId : toHide) {
        hideWindow(windowId);
    }
}

void TmuxController::restoreActiveWindowIndex(int index)
{
    int windowId = _restoredWindowIds.value(index, -1);
    if (windowId < 0) {
        for (auto it = _windowIndexes.cbegin(); it != _windowIndexes.cend(); ++it) {
            if (it.value() == index) {
                windowId = it.key();
                break;
            }
        }
    }
    const int tabIndex = tabIndexForWindow(windowId);
    if (auto *container = _viewManager->activeContainer(); container && tabIndex >= 0) {
        container->setCurrentIndex(tabIndex, Qt::OtherFocusReason);
    }
}

void TmuxController::restoreWorkspace(const TmuxWorkspaceSnapshot &snapshot, const QString &launchToken, WorkspaceRestoreCallback callback)
{
    if (!snapshot.isValid() || launchToken.isEmpty() || _gateway == nullptr || _sessionId < 0) {
        callback(WorkspaceRestoreResult::Failed, QStringLiteral("the saved tmux workspace is incomplete"));
        return;
    }

    QPointer<TmuxController> guard(this);
    auto resyncThenFinish = [guard, snapshot, callback](WorkspaceRestoreResult result, const QString &error) {
        if (!guard) {
            callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux window closed during workspace restore"));
            return;
        }
        auto completed = std::make_shared<bool>(false);
        auto connection = std::make_shared<QMetaObject::Connection>();
        auto finish = [guard, snapshot, callback, result, error, completed, connection](bool timedOut) {
            if (*completed) {
                return;
            }
            *completed = true;
            if (guard) {
                QObject::disconnect(*connection);
            }
            if (timedOut) {
                callback(WorkspaceRestoreResult::Failed, QStringLiteral("tmux did not finish rebuilding the restored workspace"));
            } else {
                guard->_restoredWindowIds.clear();
                if (result == WorkspaceRestoreResult::ColdRestore) {
                    QList<TmuxWindowSnapshot> savedWindows = snapshot.windows;
                    std::sort(savedWindows.begin(), savedWindows.end(), [](const TmuxWindowSnapshot &a, const TmuxWindowSnapshot &b) {
                        return a.index < b.index;
                    });
                    QList<QPair<int, int>> currentWindows;
                    for (auto it = guard->_windowIndexes.cbegin(); it != guard->_windowIndexes.cend(); ++it) {
                        currentWindows.append(qMakePair(it.value(), it.key()));
                    }
                    std::sort(currentWindows.begin(), currentWindows.end());
                    if (savedWindows.size() != currentWindows.size()) {
                        callback(WorkspaceRestoreResult::Failed, QStringLiteral("the rebuilt tmux window set does not match the saved workspace"));
                        return;
                    }
                    for (int i = 0; i < savedWindows.size(); ++i) {
                        guard->_restoredWindowIds.insert(savedWindows.at(i).index, currentWindows.at(i).second);
                    }
                }
                callback(result, error);
            }
        };
        *connection = QObject::connect(guard, &TmuxController::initialWindowsOpened, guard, [finish]() {
            finish(false);
        });
        QTimer::singleShot(10000, guard, [finish]() {
            finish(true);
        });
        guard->initialize();
    };

    auto pollForPeerRestore = [guard, snapshot, resyncThenFinish, callback]() {
        auto attempts = std::make_shared<int>(0);
        auto poll = std::make_shared<std::function<void()>>();
        *poll = [guard, snapshot, resyncThenFinish, callback, attempts, poll]() {
            if (!guard || !guard->_gateway) {
                *poll = {};
                callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux connection closed while another window restored the workspace"));
                return;
            }
            guard->_gateway->sendCommand(
                TmuxCommand(QStringLiteral("show-options"))
                    .flag(QStringLiteral("-qv"))
                    .sessionTarget(guard->_sessionId)
                    .arg(QLatin1String(restoredSourceOption)),
                [guard, snapshot, resyncThenFinish, callback, attempts, poll](bool, const QString &response) {
                    const QString restoredSource = response.trimmed();
                    if (restoredSource == snapshotIdentity(snapshot)) {
                        *poll = {};
                        resyncThenFinish(WorkspaceRestoreResult::ColdRestore, QString());
                        return;
                    }
                    if (!restoredSource.isEmpty()) {
                        *poll = {};
                        callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux session was already restored from a different saved workspace"));
                        return;
                    }
                    ++*attempts;
                    if (*attempts >= 150 || !guard) {
                        *poll = {};
                        callback(WorkspaceRestoreResult::Failed, QStringLiteral("another kmux window did not finish restoring the shared tmux session"));
                        return;
                    }
                    QTimer::singleShot(100, guard, [poll]() {
                        (*poll)();
                    });
                });
        };
        (*poll)();
    };

    _gateway->sendCommand(
        TmuxCommand(QStringLiteral("display-message")).flag(QStringLiteral("-p")).singleQuotedArg(QStringLiteral("#{pid}:#{session_created}")),
        [this, guard, snapshot, launchToken, callback, resyncThenFinish, pollForPeerRestore](bool success, const QString &response) {
            const QStringList identityParts = response.trimmed().split(QLatin1Char(':'));
            bool pidOk = false;
            const qint64 currentServerPid = identityParts.size() == 2 ? identityParts.at(0).toLongLong(&pidOk) : 0;
            bool createdOk = false;
            const qint64 currentSessionCreated = identityParts.size() == 2 ? identityParts.at(1).toLongLong(&createdOk) : 0;
            if (!success || !pidOk || currentServerPid <= 0 || !createdOk || currentSessionCreated <= 0 || !guard) {
                callback(WorkspaceRestoreResult::Failed, QStringLiteral("could not identify the current tmux session"));
                return;
            }
            if (currentServerPid == snapshot.serverPid && currentSessionCreated == snapshot.sessionCreated) {
                callback(WorkspaceRestoreResult::WarmReattach, QString());
                return;
            }

            if (!guard || !_gateway) {
                callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux connection closed during workspace restore"));
                return;
            }
            _gateway->sendCommand(
                TmuxCommand(QStringLiteral("show-options")).flag(QStringLiteral("-qv")).sessionTarget(_sessionId).arg(QLatin1String(restoredSourceOption)),
                [this, guard, snapshot, launchToken, callback, resyncThenFinish, pollForPeerRestore](bool, const QString &markerResponse) {
                    if (!guard || !_gateway) {
                        callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux connection closed during workspace restore"));
                        return;
                    }
                    const QString restoredSource = markerResponse.trimmed();
                    if (restoredSource == snapshotIdentity(snapshot)) {
                        resyncThenFinish(WorkspaceRestoreResult::ColdRestore, QString());
                        return;
                    }
                    if (!restoredSource.isEmpty()) {
                        callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux session was already restored from a different saved workspace"));
                        return;
                    }

                    _gateway->sendCommand(
                        TmuxCommand(QStringLiteral("show-environment")).sessionTarget(_sessionId).arg(QLatin1String(restoreLaunchEnvironment)),
                        [this, guard, snapshot, launchToken, callback, resyncThenFinish, pollForPeerRestore](bool envSuccess, const QString &envResponse) {
                            if (!guard || !_gateway) {
                                callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux connection closed during workspace restore"));
                                return;
                            }
                            const QString expectedEnvironment = QLatin1String(restoreLaunchEnvironment) + QLatin1Char('=') + launchToken;
                            if (!envSuccess || envResponse.trimmed() != expectedEnvironment) {
                                // A sibling MainWindow may own the launch token for
                                // this shared session. Wait for it to publish the
                                // completion marker instead of racing the rebuild.
                                pollForPeerRestore();
                                return;
                            }

                            if (_windowToTabIndex.size() != 1) {
                                callback(WorkspaceRestoreResult::Failed,
                                         QStringLiteral("the newly-created tmux session is no longer empty; refusing to overwrite it"));
                                return;
                            }
                            const int initialWindowId = _windowToTabIndex.firstKey();
                            const QList<int> initialPanes = _windowPanes.value(initialWindowId);
                            if (initialPanes.size() != 1) {
                                callback(WorkspaceRestoreResult::Failed,
                                         QStringLiteral("the newly-created tmux session is no longer empty; refusing to overwrite it"));
                                return;
                            }

                            _gateway->sendCommand(
                                TmuxCommand(QStringLiteral("set-option"))
                                    .flag(QStringLiteral("-o"))
                                    .sessionTarget(_sessionId)
                                    .arg(QLatin1String(restoreInProgressOption))
                                    .arg(launchToken),
                                [this,
                                 guard,
                                 snapshot,
                                 launchToken,
                                 callback,
                                 resyncThenFinish,
                                 pollForPeerRestore,
                                 initialWindowId,
                                 initialPaneId = initialPanes.first()](bool lockSuccess, const QString &) {
                                    if (!guard) {
                                        callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux window closed during workspace restore"));
                                        return;
                                    }
                                    if (!lockSuccess) {
                                        // set-option -o is an atomic claim. A sibling
                                        // window won the restore race, so wait for its
                                        // completion marker rather than rebuilding twice.
                                        pollForPeerRestore();
                                        return;
                                    }

                                    auto operation = std::make_shared<ColdRestoreOperation>();
                                    operation->gateway = _gateway;
                                    operation->windows = snapshot.windows;
                                    std::sort(operation->windows.begin(),
                                              operation->windows.end(),
                                              [](const TmuxWindowSnapshot &a, const TmuxWindowSnapshot &b) {
                                                  return a.index < b.index;
                                              });
                                    operation->sessionId = _sessionId;
                                    operation->initialWindowId = initialWindowId;
                                    operation->initialPaneId = initialPaneId;
                                    operation->finished = [this, guard, snapshot, callback, resyncThenFinish](bool restored, const QString &error) {
                                        if (!guard || !_gateway) {
                                            callback(WorkspaceRestoreResult::Failed, QStringLiteral("the tmux connection closed during workspace restore"));
                                            return;
                                        }
                                        if (!restored) {
                                            _gateway->sendCommand(TmuxCommand(QStringLiteral("set-option"))
                                                                      .flag(QStringLiteral("-u"))
                                                                      .sessionTarget(_sessionId)
                                                                      .arg(QLatin1String(restoreInProgressOption)));
                                            callback(WorkspaceRestoreResult::Failed, error);
                                            return;
                                        }
                                        _gateway->sendCommand(TmuxCommand(QStringLiteral("set-option"))
                                                                  .sessionTarget(_sessionId)
                                                                  .arg(QLatin1String(restoredSourceOption))
                                                                  .arg(snapshotIdentity(snapshot)),
                                                              [this, guard, callback, resyncThenFinish](bool markerSuccess, const QString &) {
                                                                  if (!guard || !_gateway || !markerSuccess) {
                                                                      callback(WorkspaceRestoreResult::Failed,
                                                                               QStringLiteral("could not finalize the tmux workspace restore"));
                                                                      return;
                                                                  }
                                                                  // Keep the atomic claim for the lifetime of
                                                                  // this new session. A sibling whose marker
                                                                  // read raced with completion must not start a
                                                                  // second rebuild.
                                                                  resyncThenFinish(WorkspaceRestoreResult::ColdRestore, QString());
                                                              });
                                    };
                                    restoreNextWindow(operation);
                                });
                        });
                });
        });
}

int TmuxController::windowIdAtTabIndex(int tabIndex) const
{
    auto *container = _viewManager->activeContainer();
    if (!container) {
        return -1;
    }
    auto *splitter = container->viewSplitterAt(tabIndex);
    if (!splitter) {
        return -1;
    }

    bool ok = false;
    const int windowId = splitter->property(tmuxWindowIdProperty).toInt(&ok);
    return ok ? windowId : -1;
}

int TmuxController::tabIndexForWindow(int windowId) const
{
    auto *container = _viewManager->activeContainer();
    if (!container) {
        return -1;
    }
    for (int tabIndex = 0; tabIndex < container->count(); ++tabIndex) {
        if (windowIdAtTabIndex(tabIndex) == windowId) {
            return tabIndex;
        }
    }
    return -1;
}

void TmuxController::rebuildWindowToTabIndex()
{
    QMap<int, int> indexes;
    auto *container = _viewManager->activeContainer();
    if (container) {
        for (int tabIndex = 0; tabIndex < container->count(); ++tabIndex) {
            const int windowId = windowIdAtTabIndex(tabIndex);
            if (windowId >= 0 && _windowPanes.contains(windowId)) {
                indexes[windowId] = tabIndex;
            }
        }
    }
    _windowToTabIndex = std::move(indexes);
}

void TmuxController::scheduleTabOrderReconcile()
{
    if (_tabOrderDirty || _tabOrderSyncInFlight) {
        return;
    }
    _tabOrderReconcileTimer->start(0);
}

void TmuxController::reconcileTabOrder()
{
    if (_tabOrderDirty || _tabOrderSyncInFlight || _reorderingTabs) {
        return;
    }

    auto *container = _viewManager->activeContainer();
    if (!container || container->count() < 2) {
        rebuildWindowToTabIndex();
        return;
    }

    struct WindowTab {
        int windowId;
        int windowIndex;
        int currentTabIndex;
        QWidget *page;
    };
    QList<WindowTab> windowTabs;
    for (int tabIndex = 0; tabIndex < container->count(); ++tabIndex) {
        const int windowId = windowIdAtTabIndex(tabIndex);
        if (windowId < 0 || !_windowPanes.contains(windowId)) {
            continue;
        }
        // Wait until every visible window has an authoritative tmux index.
        // Mixing known and unknown indexes would make a newly-added tab jump
        // twice as its list-windows response and subscription arrive.
        if (!_windowIndexes.contains(windowId)) {
            return;
        }
        windowTabs.append({windowId, _windowIndexes.value(windowId), tabIndex, container->widget(tabIndex)});
    }
    if (windowTabs.size() < 2) {
        rebuildWindowToTabIndex();
        return;
    }

    std::stable_sort(windowTabs.begin(), windowTabs.end(), [](const WindowTab &left, const WindowTab &right) {
        if (left.windowIndex != right.windowIndex) {
            return left.windowIndex < right.windowIndex;
        }
        return left.currentTabIndex < right.currentTabIndex;
    });

    // Build the complete desired widget order so any non-tmux tabs retain
    // their existing positions while tmux tabs are permuted among their slots.
    QList<QWidget *> desiredPages;
    desiredPages.reserve(container->count());
    int nextTmuxPage = 0;
    for (int tabIndex = 0; tabIndex < container->count(); ++tabIndex) {
        const int windowId = windowIdAtTabIndex(tabIndex);
        if (windowId >= 0 && _windowPanes.contains(windowId)) {
            desiredPages.append(windowTabs.at(nextTmuxPage++).page);
        } else {
            desiredPages.append(container->widget(tabIndex));
        }
    }

    QWidget *activePage = container->currentWidget();
    QWidget *focusedWidget = QApplication::focusWidget();
    _reorderingTabs = true;
    for (int targetIndex = 0; targetIndex < desiredPages.size(); ++targetIndex) {
        const int currentIndex = container->indexOf(desiredPages.at(targetIndex));
        if (currentIndex >= 0 && currentIndex != targetIndex) {
            container->tabBar()->moveTab(currentIndex, targetIndex);
        }
    }
    _reorderingTabs = false;
    rebuildWindowToTabIndex();

    // QTabBar normally keeps the current page and its focus widget stable
    // across a move. Restore both by identity if a style/platform changed
    // either while processing the tabMoved signals.
    if (activePage && container->currentWidget() != activePage) {
        const int activeIndex = container->indexOf(activePage);
        if (activeIndex >= 0) {
            container->setCurrentIndex(activeIndex, Qt::OtherFocusReason);
        }
    }
    if (focusedWidget && activePage && (focusedWidget == activePage || activePage->isAncestorOf(focusedWidget)) && focusedWidget->isVisible()) {
        focusedWidget->setFocus(Qt::OtherFocusReason);
    }
}

bool TmuxController::isWindowVisible(int windowId) const
{
    TabbedViewContainer *container = _viewManager->activeContainer();
    const int tabIndex = tabIndexForWindow(windowId);
    return container && tabIndex >= 0 && container->currentIndex() == tabIndex;
}

bool TmuxController::shouldShowWindow(int windowId) const
{
    if (_hiddenWindows.contains(windowId)) {
        return false;
    }
    if (_restrictedWindowId >= 0 && windowId != _restrictedWindowId) {
        return false;
    }
    return true;
}

void TmuxController::hideWindow(int windowId)
{
    _hiddenWindows.insert(windowId);

    // If the active pane belonged to the window we're hiding, advance it to
    // a pane in one of the remaining tracked windows. Leaving _activePaneId
    // pointing into a no-longer-tracked window would make
    // windowIdForPane(activePaneId) return -1, and tmux's own active pane
    // doesn't update without a user-initiated focus change it can echo.
    const QList<int> hiddenPanes = _windowPanes.value(windowId);
    for (int paneId : hiddenPanes) {
        pauseUnownedPane(paneId);
    }
    if (hiddenPanes.contains(_activePaneId)) {
        _activePaneId = -1;
        for (auto it = _windowPanes.constBegin(); it != _windowPanes.constEnd(); ++it) {
            if (it.key() == windowId) {
                continue;
            }
            if (!it.value().isEmpty()) {
                _activePaneId = it.value().first();
                break;
            }
        }
    }

    // Tear down the tab and pane sessions on this side. Skipping kill-pane
    // since the tmux window itself is still alive; destroyPaneSession
    // removes the kmux Session wrapper without touching tmux.
    onWindowClosed(windowId);
}

void TmuxController::unhideWindow(int windowId)
{
    if (!_hiddenWindows.contains(windowId)) {
        return;
    }
    _hiddenWindows.remove(windowId);
    if (!_gateway) {
        return;
    }

    // List-windows for the target, apply layout to recreate the tab and
    // pane sessions, then trigger state recovery so the tmux-side pane
    // history gets replayed into the new kmux Sessions — otherwise the
    // reappeared tab starts empty despite tmux still holding the content.
    const TmuxFormatSpec windowsSpec = listWindowsFormatSpec();
    const int expectedSessionId = _sessionId;
    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-windows")).windowTarget(windowId).format(windowsSpec),
                          [this, windowId, windowsSpec, expectedSessionId](bool success, const QString &response) {
                              if (!success || response.isEmpty() || _sessionId != expectedSessionId || !shouldShowWindow(windowId)) {
                                  return;
                              }
                              for (const TmuxFormatSpec::Row &row : windowsSpec.parseRows(response)) {
                                  const QString idToken = row.value(QStringLiteral("window_id"));
                                  bool idOk = false;
                                  const int wId = idToken.startsWith(QLatin1Char('@')) ? idToken.mid(1).toInt(&idOk) : -1;
                                  if (!idOk || wId != windowId) {
                                      continue;
                                  }
                                  bool idxOk = false;
                                  const int windowIndex = row.value(QStringLiteral("window_index")).toInt(&idxOk);
                                  if (!idxOk) {
                                      return;
                                  }
                                  const QString layout = row.value(QStringLiteral("window_layout"));
                                  const QString visibleLayout = row.value(QStringLiteral("window_visible_layout"));
                                  const bool zoomed = row.value(QStringLiteral("window_zoomed_flag")) == QLatin1String("1");
                                  auto parsed = TmuxLayoutParser::parse(layout);
                                  if (!parsed.has_value()) {
                                      return;
                                  }
                                  _windowIndexes[wId] = windowIndex;
                                  _resizeCoordinator->setWindowSize(wId, parsed.value().width, parsed.value().height);
                                  rememberPaneDimensions(_stateRecovery, parsed.value());
                                  const State previousState = _state;
                                  setState(State::ApplyingLayout);
                                  applyWindowLayout(wId, parsed.value());
                                  setState(previousState);
                                  applyZoomStateFromVisibleLayout(wId, visibleLayout, zoomed);

                                  _stateRecovery->queryPaneStates(wId);
                                  const QList<int> panesInWindow = _windowPanes.value(wId);
                                  for (int paneId : panesInWindow) {
                                      if (_stateRecovery->isPendingCapture(paneId)) {
                                          continue;
                                      }
                                      _paneManager->suppressOutput(paneId);
                                      _stateRecovery->capturePaneHistory(paneId);
                                  }
                                  return;
                              }
                          });
}

bool TmuxController::isPaneOwnedByOtherWindow(int paneId, int excludedWindowId) const
{
    for (auto it = _windowPanes.constBegin(); it != _windowPanes.constEnd(); ++it) {
        if (it.key() != excludedWindowId && it.value().contains(paneId)) {
            return true;
        }
    }
    return false;
}

void TmuxController::applyZoomStateFromVisibleLayout(int windowId, const QString &visibleLayout, bool zoomed)
{
    if (!zoomed) {
        if (_zoomedWindows.remove(windowId)) {
            clearMaximizeInWindow(windowId);
        }
        return;
    }
    _zoomedWindows.insert(windowId);
    auto visibleParsed = TmuxLayoutParser::parse(visibleLayout);
    if (!visibleParsed.has_value()) {
        return;
    }
    std::function<int(const TmuxLayoutNode &)> findLeafPane = [&](const TmuxLayoutNode &node) -> int {
        if (node.type == TmuxLayoutNodeType::Leaf) {
            return node.paneId;
        }
        for (const auto &child : node.children) {
            int id = findLeafPane(child);
            if (id >= 0) {
                return id;
            }
        }
        return -1;
    };
    const int zoomedPaneId = findLeafPane(visibleParsed.value());
    if (zoomedPaneId >= 0) {
        maximizePaneInWindow(windowId, zoomedPaneId, QSize(visibleParsed->width, visibleParsed->height));
    }
}

void TmuxController::showOnlyWindow(int windowId)
{
    _restrictedWindowId = windowId;
}

void TmuxController::applyWindowLayout(int windowId, const TmuxLayoutNode &layout)
{
    // Collect pane IDs from the layout tree
    QList<int> paneIds;
    std::function<void(const TmuxLayoutNode &)> collectPanes = [&](const TmuxLayoutNode &node) {
        if (node.type == TmuxLayoutNodeType::Leaf) {
            paneIds.append(node.paneId);
        } else {
            for (const auto &child : node.children) {
                collectPanes(child);
            }
        }
    };
    collectPanes(layout);
    if (!shouldShowWindow(windowId)) {
        for (int paneId : paneIds) {
            pauseUnownedPane(paneId);
        }
        return;
    }

    QList<int> oldPaneIds = _windowPanes.value(windowId);
    _windowPanes[windowId] = paneIds;

    // Ensure all pane sessions exist, and resume panes moved from an unowned
    // window. They need a fresh snapshot of output dropped while paused.
    QList<int> resumedPanes;
    for (int paneId : paneIds) {
        _paneManager->createPaneSession(paneId);
        if (_pausedOutputPanes.remove(paneId) && _gateway) {
            _paneManager->suppressOutput(paneId);
            _gateway->sendCommand(TmuxCommand(QStringLiteral("refresh-client"))
                                      .flag(QStringLiteral("-A"))
                                      .singleQuotedArg(QLatin1Char('%') + QString::number(paneId) + QStringLiteral(":continue")));
            resumedPanes.append(paneId);
        }
    }

    int tabIndex = tabIndexForWindow(windowId);
    int newTabIndex = _layoutManager->applyLayout(tabIndex, layout);
    if (newTabIndex >= 0) {
        if (auto *container = _viewManager->activeContainer()) {
            if (auto *splitter = container->viewSplitterAt(newTabIndex)) {
                splitter->setProperty(tmuxWindowIdProperty, windowId);
            }
        }
        rebuildWindowToTabIndex();
        scheduleTabOrderReconcile();
    }

    // Defer destruction of removed panes by one event-loop turn so back-to-back
    // %layout-change notifications from cross-window swap-pane / join-pane /
    // break-pane both update _windowPanes first, preserving live pane sessions
    // that moved into another window.
    if (tabIndex >= 0) {
        QList<int> removedPanes;
        for (int oldPaneId : oldPaneIds) {
            if (!paneIds.contains(oldPaneId) && !isPaneOwnedByOtherWindow(oldPaneId, windowId)) {
                removedPanes.append(oldPaneId);
            }
        }
        if (!removedPanes.isEmpty()) {
            QTimer::singleShot(0, this, [this, removedPanes]() {
                for (int oldPaneId : removedPanes) {
                    if (windowIdForPane(oldPaneId) < 0) {
                        _paneManager->destroyPaneSession(oldPaneId);
                    }
                }
            });
        }
    }

    // Initialization already recovers all tracked panes after applying layouts.
    if (!resumedPanes.isEmpty() && _state != State::Initializing) {
        rememberPaneDimensions(_stateRecovery, layout);
        _stateRecovery->queryPaneStates(windowId);
        for (int paneId : resumedPanes) {
            _stateRecovery->capturePaneHistory(paneId);
        }
    }

    // Pane input stays closed until this authoritative query establishes
    // whether the control client currently owns a tmux mode. Query immediately
    // after creating the views so a newly split pane does not wait for the
    // periodic metadata refresh before it can accept normal input.
    _paneManager->queryPaneTitleInfo();
}

void TmuxController::refreshPaneTitles()
{
    _paneManager->queryPaneTitleInfo();
    if (_workspaceSnapshotDirty) {
        refreshWorkspaceSnapshot();
    }
}

void TmuxController::resetWorkspaceSnapshotQuery()
{
    _workspaceSnapshotTimer->stop();
    ++_workspaceSnapshotEpoch;
    _workspaceSnapshotClock.invalidate();
    _workspaceSnapshotInFlight = false;
    _workspaceSnapshotDirty = false;
}

void TmuxController::refreshWorkspaceSnapshot()
{
    _workspaceSnapshotDirty = true;
    if (!_workspaceSnapshotInFlight && !_workspaceSnapshotTimer->isActive()) {
        // Preserve the old polling ceiling even during frequent focus or
        // layout changes; the pending query observes the latest workspace.
        const int delay = _workspaceSnapshotClock.isValid() ? qMax(0LL, 2000LL - _workspaceSnapshotClock.elapsed()) : 0;
        _workspaceSnapshotTimer->start(delay);
    }
}

void TmuxController::sendWorkspaceSnapshotQuery()
{
    if (_sessionId < 0 || _gateway == nullptr) {
        return;
    }

    // There is exactly one active pane per window. Send the complete layout
    // only on that row, so a P-pane layout is not repeated P times.
    const QString layoutField = QStringLiteral("?pane_active,#{window_layout},");
    auto spec = std::make_shared<TmuxFormatSpec>(QStringList{
        QStringLiteral("pid"),
        QStringLiteral("session_created"),
        QStringLiteral("session_name"),
        QStringLiteral("window_id"),
        QStringLiteral("window_index"),
        QStringLiteral("window_name"),
        layoutField,
        QStringLiteral("window_active"),
        QStringLiteral("pane_id"),
        QStringLiteral("pane_current_path"),
        QStringLiteral("pane_active"),
    });

    _workspaceSnapshotDirty = false;
    _workspaceSnapshotInFlight = true;
    _workspaceSnapshotClock.start();
    const quint64 epoch = _workspaceSnapshotEpoch;
    const int requestedSession = _sessionId;
    const QSet<int> pausedAtRequest = _pausedOutputPanes;
    _gateway->sendCommand(
        TmuxCommand(QStringLiteral("list-panes")).flag(QStringLiteral("-s")).sessionTarget(_sessionId).format(*spec),
        [this, spec, layoutField, requestedSession, pausedAtRequest, epoch](bool success, const QString &response) {
            if (epoch != _workspaceSnapshotEpoch) {
                return;
            }
            _workspaceSnapshotInFlight = false;
            if (_workspaceSnapshotDirty) {
                refreshWorkspaceSnapshot();
            }
            if (!success) {
                // Retry on the next poll, without spinning on a failed query.
                _workspaceSnapshotDirty = true;
            }
            if (!success || _sessionId != requestedSession) {
                return;
            }

            TmuxWorkspaceSnapshot snapshot;
            QMap<int, TmuxWindowSnapshot> windowsById;
            QSet<int> livePanes;
            for (const TmuxFormatSpec::Row &row : spec->parseRows(response)) {
                bool pidOk = false;
                const qint64 serverPid = row.value(QStringLiteral("pid")).toLongLong(&pidOk);
                bool createdOk = false;
                const qint64 sessionCreated = row.value(QStringLiteral("session_created")).toLongLong(&createdOk);
                const QString sessionName = row.value(QStringLiteral("session_name"));
                const QString windowToken = row.value(QStringLiteral("window_id"));
                const QString paneToken = row.value(QStringLiteral("pane_id"));
                bool windowOk = false;
                bool paneOk = false;
                const int windowId = windowToken.startsWith(QLatin1Char('@')) ? windowToken.mid(1).toInt(&windowOk) : -1;
                const int paneId = paneToken.startsWith(QLatin1Char('%')) ? paneToken.mid(1).toInt(&paneOk) : -1;
                bool indexOk = false;
                const int windowIndex = row.value(QStringLiteral("window_index")).toInt(&indexOk);
                if (!pidOk || serverPid <= 0 || !createdOk || sessionCreated <= 0 || sessionName.isEmpty() || !windowOk || !paneOk || !indexOk) {
                    return;
                }

                if (snapshot.serverPid == 0) {
                    snapshot.serverPid = serverPid;
                    snapshot.sessionCreated = sessionCreated;
                    snapshot.sessionName = sessionName;
                } else if (snapshot.serverPid != serverPid || snapshot.sessionCreated != sessionCreated || snapshot.sessionName != sessionName) {
                    return;
                }

                TmuxWindowSnapshot &window = windowsById[windowId];
                if (window.windowId < 0) {
                    window.windowId = windowId;
                    window.index = windowIndex;
                    window.name = row.value(QStringLiteral("window_name"));
                    window.active = row.value(QStringLiteral("window_active")).toInt() != 0;
                }
                const QString layout = row.value(layoutField);
                if (!layout.isEmpty()) {
                    window.layout = layout;
                }

                livePanes.insert(paneId);
                TmuxPaneSnapshot pane;
                pane.paneId = paneId;
                pane.workingDirectory = row.value(QStringLiteral("pane_current_path"));
                pane.active = row.value(QStringLiteral("pane_active")).toInt() != 0;
                window.panes.append(std::move(pane));
            }

            QList<TmuxWindowSnapshot> windows = windowsById.values();
            std::sort(windows.begin(), windows.end(), [](const TmuxWindowSnapshot &a, const TmuxWindowSnapshot &b) {
                return a.index < b.index;
            });
            snapshot.windows = std::move(windows);
            if (snapshot.isValid()) {
                // Prune closed panes without removing subscriptions added while
                // this query was in flight.
                _pausedOutputPanes.subtract(pausedAtRequest - livePanes);
                _workspaceSnapshot = std::move(snapshot);
            }
        });
}

void TmuxController::handleListWindowsResponse(bool success, const QString &response, const TmuxFormatSpec &spec)
{
    if (!success || response.isEmpty()) {
        return;
    }

    // Helper to collect all pane IDs from a layout tree.
    std::function<void(const TmuxLayoutNode &, QSet<int> &)> collectPaneIds = [&](const TmuxLayoutNode &node, QSet<int> &out) {
        if (node.type == TmuxLayoutNodeType::Leaf) {
            out.insert(node.paneId);
        } else {
            for (const auto &child : node.children) {
                collectPaneIds(child, out);
            }
        }
    };

    // _state is already Initializing (which subsumes ApplyingLayout)
    QSet<int> newWindowIds;
    QSet<int> newPaneIds;
    struct PendingZoom {
        int windowId;
        QString visibleLayout;
        bool zoomed;
    };
    QList<PendingZoom> pendingZooms;

    for (const TmuxFormatSpec::Row &row : spec.parseRows(response)) {
        const QString idToken = row.value(QStringLiteral("window_id"));
        bool idOk = false;
        const int windowId = idToken.startsWith(QLatin1Char('@')) ? idToken.mid(1).toInt(&idOk) : -1;
        bool idxOk = false;
        const int windowIndex = row.value(QStringLiteral("window_index")).toInt(&idxOk);
        if (!idOk || windowId < 0 || !idxOk) {
            continue;
        }
        const QString layout = row.value(QStringLiteral("window_layout"));
        const QString visibleLayout = row.value(QStringLiteral("window_visible_layout"));
        const bool zoomed = row.value(QStringLiteral("window_zoomed_flag")) == QLatin1String("1");

        auto parsed = TmuxLayoutParser::parse(layout);
        if (parsed.has_value()) {
            _windowIndexes[windowId] = windowIndex;
            _resizeCoordinator->setWindowSize(windowId, parsed.value().width, parsed.value().height);
            rememberPaneDimensions(_stateRecovery, parsed.value());
            applyWindowLayout(windowId, parsed.value());
            if (shouldShowWindow(windowId)) {
                pendingZooms.append({windowId, visibleLayout, zoomed});
            }
            newWindowIds.insert(windowId);
            collectPaneIds(parsed.value(), newPaneIds);
        }
    }

    // Remove windows/panes that belong to a previous session (or were
    // closed while detached). Done after applying the new layout so that
    // the view container is never empty during the transition.
    removeStaleWindowsAndPanes(newWindowIds, newPaneIds);

    for (const PendingZoom &z : pendingZooms) {
        applyZoomStateFromVisibleLayout(z.windowId, z.visibleLayout, z.zoomed);
    }

    // Query pane state for each window before capturing history
    for (auto it = _windowPanes.constBegin(); it != _windowPanes.constEnd(); ++it) {
        _stateRecovery->queryPaneStates(it.key());
    }

    // Suppress %output delivery and capture pane history for all panes.
    // %output arriving during capture would mix ANSI-escaped terminal output
    // with the plain-text capture-pane content, producing garbled display.
    _paneManager->suppressAllOutput();
    const auto paneIds = _paneManager->allPaneIds();
    for (int paneId : paneIds) {
        _stateRecovery->capturePaneHistory(paneId);
    }

    setState(State::Idle);
    _windowsInitializedAfterRebind = true;
    maybeReplayClientSizes();
    refreshPaneTitles();
    refreshWorkspaceSnapshot();
    _paneTitleTimer->start();
    Q_EMIT initialWindowsOpened();
}

void TmuxController::onLayoutChanged(int windowId, const QString &layout, const QString &visibleLayout, bool zoomed)
{
    qCDebug(KonsoleTmuxController) << "onLayoutChanged: windowId=" << windowId << "layout=" << layout << "zoomed=" << zoomed << "state=" << static_cast<int>(_state);

    auto parsed = TmuxLayoutParser::parse(layout);
    if (parsed.has_value()) {
        // Always track the actual tmux window size, even during drag —
        // onSplitterMoved needs to know the real window dimensions so
        // select-layout doesn't exceed the tmux window size.
        _resizeCoordinator->setWindowSize(windowId, parsed.value().width, parsed.value().height);
        // Pause recovery captures plain text and then restores terminal state.
        // Keep its target grid current too; otherwise a resize between initial
        // attach and a later %pause can shrink the emulation back to stale
        // dimensions and make resumed output disappear off-screen.
        rememberPaneDimensions(_stateRecovery, parsed.value());
    }

    if (parsed.has_value() && !shouldShowWindow(windowId)) {
        applyWindowLayout(windowId, parsed.value());
        return;
    }

    // Skip layout-change notifications while dragging a splitter — they are
    // echo-backs of our own select-layout commands and would create a feedback
    // loop (select-layout → %layout-change → applyLayout → setSizes →
    // splitterMoved → select-layout …).
    if (_state == State::Dragging) {
        qCDebug(KonsoleTmuxController) << "onLayoutChanged: SKIPPING layout apply — state is Dragging";
        return;
    }

    // Handle zoom state transitions
    if (!zoomed && _zoomedWindows.contains(windowId)) {
        // Exiting zoom — clear Konsole's maximize state before applying layout
        _zoomedWindows.remove(windowId);
        clearMaximizeInWindow(windowId);
    }

    // While zoomed, keep _windowPanes reconciled if background panes were
    // added/killed, and re-apply the zoomed pane's full window grid without
    // unzooming the splitter when only the window size or zoomed pane changed.
    if (zoomed && _zoomedWindows.contains(windowId)) {
        if (parsed.has_value()) {
            QList<int> newPaneIds;
            std::function<void(const TmuxLayoutNode &)> collect = [&](const TmuxLayoutNode &node) {
                if (node.type == TmuxLayoutNodeType::Leaf) {
                    newPaneIds.append(node.paneId);
                } else {
                    for (const auto &child : node.children) {
                        collect(child);
                    }
                }
            };
            collect(parsed.value());
            if (newPaneIds != _windowPanes.value(windowId)) {
                clearMaximizeInWindow(windowId);
                const State previousState = _state;
                setState(State::ApplyingLayout);
                applyWindowLayout(windowId, parsed.value());
                setState(previousState);
            }
        }
        applyZoomStateFromVisibleLayout(windowId, visibleLayout, true);
        return;
    }

    if (parsed.has_value()) {
        const State previousState = _state;
        setState(State::ApplyingLayout);
        applyWindowLayout(windowId, parsed.value());
        setState(previousState);

        // After applying a layout, (re-)focus the active pane if it belongs
        // to this window. This handles two cases:
        // 1. %window-pane-changed arrived before %layout-change — the pane
        //    session didn't exist yet, so we deferred focus.
        // 2. A subsequent %layout-change rebuilt the splitter tree, destroying
        //    the previously focused display — we need to focus the new one.
        // Do it both synchronously and deferred: showEvent on freshly-inserted
        // splitters runs setFocusProxy during queued event delivery and can
        // steal focus from the pane we just focused, so retry after the event
        // loop drains.
        // Layout updates arrive for background windows too. Rebuilding a
        // hidden tab must not move keyboard focus into it; otherwise the
        // visible tab keeps being drawn while typing goes to the old pane.
        if (isWindowVisible(windowId) && _activePaneId >= 0 && _windowPanes.value(windowId).contains(_activePaneId)) {
            const int targetPaneId = _activePaneId;
            focusPane(targetPaneId);
            QTimer::singleShot(0, this, [this, windowId, targetPaneId]() {
                if (isWindowVisible(windowId) && _activePaneId == targetPaneId && _windowPanes.value(windowId).contains(targetPaneId)) {
                    focusPane(targetPaneId);
                }
            });
        }

        // Entering zoom — the full layout was applied above (it contains all panes),
        // now maximize the zoomed pane using Konsole's local maximize.
        if (zoomed && !_zoomedWindows.contains(windowId)) {
            applyZoomStateFromVisibleLayout(windowId, visibleLayout, true);
        }
    }
}

void TmuxController::onWindowAdded(int windowId)
{
    if (_state == State::Initializing || !_gateway) {
        return;
    }
    const TmuxFormatSpec windowsSpec = listWindowsFormatSpec();
    const int expectedSessionId = _sessionId;
    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-windows")).windowTarget(windowId).format(windowsSpec),
                          [this, windowId, windowsSpec, expectedSessionId](bool success, const QString &response) {
                              if (!success || response.isEmpty() || _sessionId != expectedSessionId) {
                                  return;
                              }
                              for (const TmuxFormatSpec::Row &row : windowsSpec.parseRows(response)) {
                                  const QString idToken = row.value(QStringLiteral("window_id"));
                                  bool idOk = false;
                                  const int wId = idToken.startsWith(QLatin1Char('@')) ? idToken.mid(1).toInt(&idOk) : -1;
                                  if (!idOk || wId != windowId) {
                                      continue;
                                  }
                                  bool idxOk = false;
                                  const int windowIndex = row.value(QStringLiteral("window_index")).toInt(&idxOk);
                                  if (!idxOk) {
                                      return;
                                  }
                                  const QString layout = row.value(QStringLiteral("window_layout"));
                                  const QString visibleLayout = row.value(QStringLiteral("window_visible_layout"));
                                  const bool zoomed = row.value(QStringLiteral("window_zoomed_flag")) == QLatin1String("1");
                                  auto parsed = TmuxLayoutParser::parse(layout);
                                  if (parsed.has_value()) {
                                      // Identify panes that didn't already exist so we can
                                      // recover any initial output / linked-window history
                                      // missed during the async list-windows RTT.
                                      QSet<int> existedBefore;
                                      for (int existingPaneId : _paneManager->allPaneIds()) {
                                          existedBefore.insert(existingPaneId);
                                      }
                                      _windowIndexes[wId] = windowIndex;
                                      _resizeCoordinator->setWindowSize(wId, parsed.value().width, parsed.value().height);
                                      rememberPaneDimensions(_stateRecovery, parsed.value());
                                      const State previousState = _state;
                                      setState(State::ApplyingLayout);
                                      applyWindowLayout(wId, parsed.value());
                                      setState(previousState);
                                      if (shouldShowWindow(wId)) {
                                          applyZoomStateFromVisibleLayout(wId, visibleLayout, zoomed);
                                          QList<int> freshPanes;
                                          for (int paneId : _windowPanes.value(wId)) {
                                              if (!existedBefore.contains(paneId) && !_stateRecovery->isPendingCapture(paneId)) {
                                                  freshPanes.append(paneId);
                                              }
                                          }
                                          if (!freshPanes.isEmpty()) {
                                              _stateRecovery->queryPaneStates(wId);
                                              for (int paneId : freshPanes) {
                                                  _paneManager->suppressOutput(paneId);
                                                  _stateRecovery->capturePaneHistory(paneId);
                                              }
                                          }
                                      }

                                      // applyWindowLayout makes a newly-added tab visible. Keep
                                      // tmux's active window in sync before advertising its size:
                                      // with multiple attached clients, window-size=latest ignores
                                      // a per-window size until one client has selected a window
                                      // created detached by an external process.
                                      if (isWindowVisible(wId)) {
                                          if (_windowPanes.value(wId).contains(_activePaneId)) {
                                              focusPane(_activePaneId);
                                          }
                                          requestSelectWindow(wId);
                                          _resizeCoordinator->sendClientSize();
                                      }
                                  }
                                  return;
                              }
                          });
}

void TmuxController::onWindowClosed(int windowId)
{
    // Destroy pane sessions for this window unless another window now owns them
    // (e.g., cross-window join-pane / swap-pane).
    if (_windowPanes.contains(windowId)) {
        const QList<int> panes = _windowPanes[windowId];
        for (int paneId : panes) {
            if (!isPaneOwnedByOtherWindow(paneId, windowId)) {
                _paneManager->destroyPaneSession(paneId);
            }
        }
    }
    _windowToTabIndex.remove(windowId);
    _windowIndexes.remove(windowId);
    _windowPanes.remove(windowId);
    _zoomedWindows.remove(windowId);
    rebuildWindowToTabIndex();
}

void TmuxController::removeStaleWindowsAndPanes(const QSet<int> &newWindowIds, const QSet<int> &newPaneIds)
{
    const auto trackedWindows = _windowToTabIndex.keys();
    for (int windowId : trackedWindows) {
        if (!newWindowIds.contains(windowId)) {
            onWindowClosed(windowId);
        }
    }
    // Destroy orphaned pane sessions (shouldn't normally happen once windows
    // have been pruned, but guard against layout drift).
    const auto trackedPanes = _paneManager->allPaneIds();
    for (int paneId : trackedPanes) {
        if (!newPaneIds.contains(paneId)) {
            _paneManager->destroyPaneSession(paneId);
        }
    }
}

void TmuxController::onWindowRenamed(int windowId, const QString &name)
{
    Q_UNUSED(windowId)
    Q_UNUSED(name)
    // Tab text and OS caption are driven by the Konsole title format
    // pipeline (ViewProperties::title <- Session::getDynamicTitle).
    // tmux's window_name is not part of Konsole's format vocabulary, so
    // a tmux-side rename has no effect on the tab text by itself; what
    // matters is that pane_current_command / pane_current_path stay in
    // sync, which we refresh here.
    _paneManager->queryPaneTitleInfo();
}

void TmuxController::onWindowPaneChanged(int windowId, int paneId)
{
    // Pane selections are broadcast for background tabs and detached windows
    // too. Adopting those panes redirects send-prefix away from the visible
    // terminal, while ordinary input still goes to that terminal's session.
    // Keep accepting notifications before a new window's tab exists so its
    // layout can finish creating and focusing the selected pane.
    if (!shouldShowWindow(windowId) || (tabIndexForWindow(windowId) >= 0 && !isWindowVisible(windowId))) {
        qCDebug(KonsoleTmuxController) << "onWindowPaneChanged: ignoring pane" << paneId << "in @" << windowId << "— not the visible window";
        return;
    }
    _activePaneId = paneId;
    focusPane(paneId);
}

bool TmuxController::focusPane(int paneId)
{
    Session *session = _paneManager->sessionForPane(paneId);
    if (!session) {
        return false;
    }
    const auto displays = session->views();
    if (!displays.isEmpty()) {
        auto *display = displays.first();
        // OtherFocusReason marks this as programmatic (driven by a tmux
        // notification), so the echo-to-tmux path in
        // ViewManager::controllerChanged skips it and avoids a feedback loop.
        display->setFocus(Qt::OtherFocusReason);
        return true;
    }
    return false;
}

void TmuxController::maximizePaneInWindow(int windowId, int paneId, const QSize &gridSize)
{
    int tabIndex = tabIndexForWindow(windowId);
    if (tabIndex < 0) {
        return;
    }
    TabbedViewContainer *container = _viewManager->activeContainer();
    if (!container) {
        return;
    }
    ViewSplitter *splitter = container->viewSplitterAt(tabIndex);
    if (!splitter) {
        return;
    }
    Session *session = _paneManager->sessionForPane(paneId);
    if (!session) {
        return;
    }
    const auto displays = session->views();
    if (displays.isEmpty()) {
        return;
    }
    splitter->setMaximizedTerminal(displays.first());
    displays.first()->setForcedSize(gridSize.width(), gridSize.height());
    _stateRecovery->setPaneDimensions(paneId, gridSize.width(), gridSize.height());
}

void TmuxController::clearMaximizeInWindow(int windowId)
{
    int tabIndex = tabIndexForWindow(windowId);
    if (tabIndex < 0) {
        return;
    }
    TabbedViewContainer *container = _viewManager->activeContainer();
    if (!container) {
        return;
    }
    ViewSplitter *splitter = container->viewSplitterAt(tabIndex);
    if (!splitter) {
        return;
    }
    splitter->clearMaximized();
}

void TmuxController::onSessionChanged(int sessionId, const QString &name)
{
    const bool switchingSessions = (_sessionId >= 0 && _sessionId != sessionId);
    _sessionId = sessionId;
    _sessionName = name;
    if (switchingSessions) {
        // Window restrictions and hidden/zoomed window sets belong to the
        // previous session. Keeping _restrictedWindowId across a session switch
        // would filter out every window of the new session and close the window.
        _restrictedWindowId = -1;
        _hiddenWindows.clear();
        _zoomedWindows.clear();
    }
    // tmux resets per-client output offsets when switching sessions.
    _pausedOutputPanes.clear();
    // Don't tear down old windows/panes before the new session's are in place:
    // doing so empties the view container and closes the MainWindow via
    // ViewManager::empty(). Instead, reinitialize from tmux — applyWindowLayout
    // will create new tabs for the new session's windows — and prune whatever
    // windows/panes aren't part of the new session at the end of
    // handleListWindowsResponse.
    _paneTitleTimer->stop();
    _resizeCoordinator->stop();
    _stateRecovery->clear();
    initialize();
}

void TmuxController::onSessionWindowChanged(int sessionId, int windowId)
{
    if (sessionId != _sessionId) {
        return;
    }
    // Ignore windows this controller doesn't display. A multi-window kmux
    // session keeps several controllers/clients on one tmux session; when a
    // sibling client makes its window active, tmux broadcasts
    // %session-window-changed to us too. Acting on it here would switch focus
    // and point _activePaneId at a window we hide (e.g. one detached into its
    // own kmux MainWindow), so a later split would target that invisible
    // window instead of the one the user is looking at.
    if (!shouldShowWindow(windowId)) {
        qCDebug(KonsoleTmuxController) << "onSessionWindowChanged: ignoring @" << windowId << "— not shown on this controller";
        return;
    }
    // tmux just switched the active window in our session — most often
    // because the user picked a different window in the tree switcher
    // (TmuxTreeSwitcher::activateCurrent → requestSelectWindow), or via
    // Prefix+0..9 / next-window / etc. Bring the matching Konsole tab to
    // the front. Without this, focusPane below only moves focus inside a
    // *hidden* tab — leaving the user looking at whichever tab they were
    // viewing when they opened the picker (the "i stay on the tab i was
    // on" symptom). Use OtherFocusReason so the echo-to-tmux path in
    // ViewManager::controllerChanged treats this as programmatic and
    // skips bouncing a redundant select-window back to tmux. setFocus on
    // the active TerminalDisplay drives the title-update chain
    // (compositeFocusChanged → viewFocused → controllerChanged →
    // MainWindow::updateWindowCaption); QStackedLayout's own setFocus on
    // the page widget doesn't always reach the inner display.
    int tabIndex = tabIndexForWindow(windowId);
    if (auto *container = _viewManager->activeContainer(); container && tabIndex >= 0) {
        container->setCurrentIndex(tabIndex, Qt::OtherFocusReason);
        if (auto *splitter = container->viewSplitterAt(tabIndex)) {
            if (TerminalDisplay *td = splitter->activeTerminalDisplay()) {
                td->setFocus(Qt::OtherFocusReason);
            }
        }
        qCDebug(KonsoleTmuxController) << "onSessionWindowChanged: switched Konsole tab to" << tabIndex
                                       << "for tmux window @" << windowId;
    }
    if (!_gateway) {
        return;
    }
    // Query the active pane of the new window so our _activePaneId stays
    // in sync, then focus its TerminalDisplay (now visible because the
    // tab swap above brought its parent tab forward).
    const int expectedSessionId = _sessionId;
    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-panes")).windowTarget(windowId).format(QStringLiteral("#{pane_id} #{pane_active}")),
                          [this, windowId, expectedSessionId](bool success, const QString &response) {
                              if (!success || _sessionId != expectedSessionId)
                                  return;
                              // The window may have been hidden or switched away
                              // from between the notification and this async reply;
                              // don't steal focus to an existing background tab.
                              // Note: tmux emits %session-window-changed before
                              // %window-add for newly created windows, so if the
                              // tab does not exist yet (tabIndex < 0), still record
                              // _activePaneId for when onWindowAdded creates it.
                              if (!shouldShowWindow(windowId)) {
                                  return;
                              }
                              const bool tabExists = tabIndexForWindow(windowId) >= 0;
                              if (tabExists && !isWindowVisible(windowId)) {
                                  return;
                              }
                              const QStringList lines = response.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
                              for (const QString &line : lines) {
                                  const QStringList parts = line.split(QLatin1Char(' '));
                                  if (parts.size() < 2)
                                      continue;
                                  if (parts[1].toInt() != 0) {
                                      QString paneStr = parts[0];
                                      if (paneStr.startsWith(QLatin1Char('%'))) {
                                          int paneId = paneStr.mid(1).toInt();
                                          _activePaneId = paneId;
                                          focusPane(paneId);
                                      }
                                      break;
                                  }
                              }
                          });
}

void TmuxController::onSubscriptionChanged(const QString &name, int sessionId, int windowId, int windowIndex, int paneId, const QString &value)
{
    Q_UNUSED(paneId)
    Q_UNUSED(value)
    if (name != QLatin1String(windowOrderSubscriptionName) || sessionId != _sessionId || windowId < 0 || windowIndex < 0) {
        return;
    }

    _windowIndexes[windowId] = windowIndex;
    scheduleTabOrderReconcile();
}

void TmuxController::onTabMoved(int from, int to)
{
    Q_UNUSED(from)
    if (_reorderingTabs) {
        return;
    }

    rebuildWindowToTabIndex();
    const int movedWindowId = windowIdAtTabIndex(to);
    if (movedWindowId < 0 || !_windowPanes.contains(movedWindowId)) {
        return;
    }

    // QTabBar may emit several tabMoved signals while one mouse drag crosses
    // multiple tabs. Debounce them and synchronize the final permutation.
    _tabOrderDirty = true;
    _tabOrderSyncTimer->start();
}

void TmuxController::syncTmuxOrderFromTabs()
{
    if (_tabOrderSyncInFlight || !_tabOrderDirty) {
        return;
    }

    rebuildWindowToTabIndex();
    QList<int> desiredOrder;
    auto *container = _viewManager->activeContainer();
    if (!container) {
        _tabOrderDirty = false;
        return;
    }
    for (int tabIndex = 0; tabIndex < container->count(); ++tabIndex) {
        const int windowId = windowIdAtTabIndex(tabIndex);
        if (windowId >= 0 && _windowPanes.contains(windowId)) {
            desiredOrder.append(windowId);
        }
    }
    if (desiredOrder.size() < 2) {
        _tabOrderDirty = false;
        return;
    }

    for (int windowId : std::as_const(desiredOrder)) {
        if (!_windowIndexes.contains(windowId)) {
            _tabOrderSyncInFlight = true;
            refreshWindowIndexesForTabSync();
            return;
        }
    }

    QList<int> tmuxOrder = desiredOrder;
    std::stable_sort(tmuxOrder.begin(), tmuxOrder.end(), [this](int left, int right) {
        const int leftIndex = _windowIndexes.value(left, std::numeric_limits<int>::max());
        const int rightIndex = _windowIndexes.value(right, std::numeric_limits<int>::max());
        if (leftIndex != rightIndex) {
            return leftIndex < rightIndex;
        }
        return left < right;
    });

    QList<QPair<int, int>> swaps;
    for (int position = 0; position < desiredOrder.size(); ++position) {
        if (tmuxOrder.at(position) == desiredOrder.at(position)) {
            continue;
        }
        const int sourcePosition = tmuxOrder.indexOf(desiredOrder.at(position), position + 1);
        if (sourcePosition < 0) {
            continue;
        }
        swaps.append(qMakePair(desiredOrder.at(position), tmuxOrder.at(position)));
        tmuxOrder.swapItemsAt(position, sourcePosition);
    }

    _tabOrderDirty = false;
    if (swaps.isEmpty()) {
        scheduleTabOrderReconcile();
        return;
    }

    const int activeWindowId = windowIdAtTabIndex(container->currentIndex());

    // A sequence of swaps realizes the exact tab permutation and remains
    // well-defined even when hidden windows occupy indexes between the visible
    // ones. tmux's -d preserves the source window as current, so use the active
    // window as the source whenever it participates in a swap. If it does not
    // participate, omit -d and tmux leaves the current winlink untouched.
    if (!_gateway) {
        return;
    }
    _tabOrderSyncInFlight = true;
    for (int i = 0; i < swaps.size(); ++i) {
        auto [sourceWindowId, targetWindowId] = swaps.at(i);
        const bool activeWindowMoves = activeWindowId == sourceWindowId || activeWindowId == targetWindowId;
        if (activeWindowId == targetWindowId) {
            std::swap(sourceWindowId, targetWindowId);
        }

        auto callback = (i == swaps.size() - 1) ? TmuxGateway::CommandCallback([this](bool, const QString &) {
            refreshWindowIndexesForTabSync();
        })
                                                : TmuxGateway::CommandCallback();
        TmuxCommand command(QStringLiteral("swap-window"));
        if (activeWindowMoves) {
            command.flag(QStringLiteral("-d"));
        }
        _gateway->sendCommand(command.windowSource(sourceWindowId).windowTarget(targetWindowId), std::move(callback));
    }
}

void TmuxController::refreshWindowIndexesForTabSync()
{
    const int requestedSessionId = _sessionId;
    if (requestedSessionId < 0 || !_gateway) {
        _tabOrderSyncInFlight = false;
        return;
    }

    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-windows")).sessionTarget(requestedSessionId).format(QStringLiteral("#{window_id} #{window_index}")),
                          [this, requestedSessionId](bool success, const QString &response) {
                              if (requestedSessionId != _sessionId) {
                                  _tabOrderSyncInFlight = false;
                                  return;
                              }
                              if (success) {
                                  const QStringList lines = response.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
                                  for (const QString &line : lines) {
                                      const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                                      if (parts.size() != 2 || !parts[0].startsWith(QLatin1Char('@'))) {
                                          continue;
                                      }
                                      bool windowIdOk = false;
                                      bool windowIndexOk = false;
                                      const int windowId = parts[0].mid(1).toInt(&windowIdOk);
                                      const int windowIndex = parts[1].toInt(&windowIndexOk);
                                      if (windowIdOk && windowIndexOk) {
                                          _windowIndexes[windowId] = windowIndex;
                                      }
                                  }
                              }

                              _tabOrderSyncInFlight = false;
                              if (_tabOrderDirty) {
                                  _tabOrderSyncTimer->start(0);
                              } else {
                                  scheduleTabOrderReconcile();
                              }
                          });
}

void TmuxController::cleanup()
{
    resetWorkspaceSnapshotQuery();
    _paneTitleTimer->stop();
    _resizeCoordinator->stop();
    _stateRecovery->clear();
    _tabOrderReconcileTimer->stop();
    _tabOrderSyncTimer->stop();
    _paneManager->destroyAllPaneSessions();
    _windowToTabIndex.clear();
    _windowIndexes.clear();
    _windowPanes.clear();
    _zoomedWindows.clear();
    _tabOrderDirty = false;
    _tabOrderSyncInFlight = false;
}

QKeySequence TmuxController::prefixShortcut() const
{
    return _prefixShortcut;
}

QString TmuxController::prefixToken() const
{
    return _prefixToken;
}

const QList<TmuxController::PrefixBinding> &TmuxController::prefixBindings() const
{
    return _prefixBindings;
}

namespace
{
// Translate a tmux key token (e.g. "C-b", "M-x", "F5") into a QKeySequence.
// Returns an empty QKeySequence if the token can't be mapped (non-ASCII named
// keys beyond what we handle, compound tmux sequences, etc.).
QKeySequence tmuxTokenToShortcut(QString token)
{
    Qt::KeyboardModifiers mods;
    while (true) {
        if (token.startsWith(QStringLiteral("C-"))) {
            mods |= Qt::ControlModifier;
            token.remove(0, 2);
        } else if (token.startsWith(QStringLiteral("M-"))) {
            mods |= Qt::AltModifier;
            token.remove(0, 2);
        } else if (token.startsWith(QStringLiteral("S-"))) {
            mods |= Qt::ShiftModifier;
            token.remove(0, 2);
        } else {
            break;
        }
    }

    int key = 0;
    if (token.length() == 1) {
        // Single-character: use the ASCII code (uppercased so shortcut
        // matching is consistent).
        key = token.at(0).toUpper().unicode();
    } else if (token.compare(QStringLiteral("Up"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Up;
    } else if (token.compare(QStringLiteral("Down"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Down;
    } else if (token.compare(QStringLiteral("Left"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Left;
    } else if (token.compare(QStringLiteral("Right"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Right;
    } else if (token.compare(QStringLiteral("Space"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Space;
    } else if (token.compare(QStringLiteral("Tab"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Tab;
    } else if (token.compare(QStringLiteral("Enter"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Return;
    } else if (token.compare(QStringLiteral("BSpace"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Backspace;
    } else if (token.compare(QStringLiteral("PPage"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_PageUp;
    } else if (token.compare(QStringLiteral("NPage"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_PageDown;
    } else if (token.compare(QStringLiteral("Home"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Home;
    } else if (token.compare(QStringLiteral("End"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_End;
    } else if (token.compare(QStringLiteral("DC"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Delete;
    } else if (token.compare(QStringLiteral("IC"), Qt::CaseInsensitive) == 0) {
        key = Qt::Key_Insert;
    } else if (token.startsWith(QLatin1Char('F')) && token.length() >= 2) {
        bool ok = false;
        int n = token.mid(1).toInt(&ok);
        if (ok && n >= 1 && n <= 35) {
            key = Qt::Key_F1 + (n - 1);
        }
    }

    if (key == 0) {
        return {};
    }
    return QKeySequence(static_cast<int>(mods) | key);
}

// Parse one `list-keys -T prefix` output line into {keyToken, commandString}.
// Returns false if the line doesn't look like a binding.
bool parseBindKeyLine(const QString &line, QString &keyToken, QString &command)
{
    // Format: `bind-key [-r] -T prefix <key> <command...>`
    int pos = 0;
    auto skipSpace = [&]() {
        while (pos < line.length() && line.at(pos).isSpace())
            ++pos;
    };
    auto takeWord = [&]() {
        skipSpace();
        int start = pos;
        while (pos < line.length() && !line.at(pos).isSpace())
            ++pos;
        return line.mid(start, pos - start);
    };

    if (takeWord() != QStringLiteral("bind-key")) {
        return false;
    }
    QString token = takeWord();
    if (token == QStringLiteral("-r")) {
        token = takeWord();
    }
    if (token != QStringLiteral("-T")) {
        return false;
    }
    if (takeWord() != QStringLiteral("prefix")) {
        return false;
    }
    QString key = takeWord();
    if (key.isEmpty()) {
        return false;
    }
    // tmux formats key strings with args_escape(): tokens may be single-quoted
    // ('...'), double-quoted ("M-;"), or contain backslash-escaped punctuation
    // anywhere in the token (\", \$, \%, M-\;, C-\\). Unescape them so the
    // token matches TmuxPrefixPalette::keyEventToTmuxToken().
    if (key.length() >= 2 && key.startsWith(QLatin1Char('\'')) && key.endsWith(QLatin1Char('\''))) {
        key = key.mid(1, key.length() - 2);
    } else {
        if (key.length() >= 2 && key.startsWith(QLatin1Char('"')) && key.endsWith(QLatin1Char('"'))) {
            key = key.mid(1, key.length() - 2);
        }
        if (key.contains(QLatin1Char('\\'))) {
            QString unescaped;
            unescaped.reserve(key.length());
            for (int i = 0; i < key.length(); ++i) {
                if (key.at(i) == QLatin1Char('\\') && i + 1 < key.length()) {
                    unescaped.append(key.at(++i));
                } else {
                    unescaped.append(key.at(i));
                }
            }
            key = unescaped;
        }
    }
    skipSpace();
    QString rest = line.mid(pos).trimmed();
    if (rest.isEmpty()) {
        return false;
    }
    keyToken = key;
    command = rest;
    return true;
}
} // namespace

void TmuxController::queryPrefixBindings()
{
    if (!_gateway) {
        return;
    }
    // Query the prefix option and the binding table in parallel. Emit the
    // signal once both have landed so the shortcut and palette data are in
    // sync for consumers.
    _gateway->sendCommand(TmuxCommand(QStringLiteral("show-options -gv prefix")), [this](bool success, const QString &response) {
        if (!success) {
            return;
        }
        QString token = response.trimmed();
        // `show-options -gv prefix` prints just the value, e.g. `C-b`.
        _prefixToken = token;
        _prefixShortcut = tmuxTokenToShortcut(token);
        if (!_prefixBindings.isEmpty()) {
            Q_EMIT prefixBindingsChanged();
        }
    });
    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-keys -T prefix")), [this](bool success, const QString &response) {
        if (!success) {
            return;
        }
        QList<PrefixBinding> bindings;
        const QStringList lines = response.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        for (const QString &line : lines) {
            QString key;
            QString command;
            if (parseBindKeyLine(line, key, command)) {
                bindings.append({key, command});
            }
        }
        _prefixBindings = std::move(bindings);
        Q_EMIT prefixBindingsChanged();
    });
}

void TmuxController::onExit(const QString &reason)
{
    resetWorkspaceSnapshotQuery();
    Q_UNUSED(reason)
    // Keep pane widgets frozen so a reconnect can reuse them. Destroying them
    // here would emit ViewManager::empty() and close the MainWindow.
    _paneTitleTimer->stop();
    _resizeCoordinator->stop();
    Q_EMIT detached();
}

void TmuxController::sendClientSize()
{
    _resizeCoordinator->sendClientSize();
}

void TmuxController::setState(State newState)
{
    static const char *stateNames[] = {"Idle", "Initializing", "ApplyingLayout", "Dragging"};
    qCDebug(KonsoleTmuxController) << "setState:" << stateNames[static_cast<int>(_state)] << "→" << stateNames[static_cast<int>(newState)];
    _state = newState;
}

bool TmuxController::shouldSuppressResize() const
{
    return _state == State::ApplyingLayout || _state == State::Initializing;
}

bool TmuxController::parseListWindowsLine(const QString &line, int &windowId, int &windowIndex, QString &windowName, QString &layout)
{
    // Format: "@<id> <index> <window_name> <layout_checksum>,<layout_body>"
    // Window names can contain spaces, so we can't simply split on spaces.
    // The layout is always the last space-separated token (4 hex chars + comma + dimensions).
    int firstSpace = line.indexOf(QLatin1Char(' '));
    if (firstSpace < 0) {
        return false;
    }
    QString windowIdStr = line.left(firstSpace);
    if (!windowIdStr.startsWith(QLatin1Char('@'))) {
        return false;
    }
    windowId = windowIdStr.mid(1).toInt();

    int secondSpace = line.indexOf(QLatin1Char(' '), firstSpace + 1);
    if (secondSpace < 0) {
        return false;
    }
    bool windowIndexOk = false;
    windowIndex = line.mid(firstSpace + 1, secondSpace - firstSpace - 1).toInt(&windowIndexOk);
    if (!windowIndexOk) {
        return false;
    }

    int lastSpace = line.lastIndexOf(QLatin1Char(' '));
    if (lastSpace <= secondSpace) {
        return false;
    }
    layout = line.mid(lastSpace + 1);
    windowName = line.mid(secondSpace + 1, lastSpace - secondSpace - 1);
    return true;
}

} // namespace Konsole
