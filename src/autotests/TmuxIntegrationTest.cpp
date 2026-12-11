/*
    SPDX-FileCopyrightText: 2025 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "TmuxIntegrationTest.h"
#include "KonsoleSettings.h"
#include "TmuxTestFixture.h"

#include <KActionCollection>
#include <KConfig>
#include <KConfigGroup>
#include <KMessageBox>
#include <KMessageWidget>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCommandLineParser>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLineEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTabBar>
#include <QTest>
#include <QTreeView>
#include <QUuid>

#include <algorithm>

#include "../Application.h"
#include "../Emulation.h"
#include "../MainWindow.h"
#include "../RenameTabDialog.h"
#include "../Screen.h"
#include "../ScreenWindow.h"
#include "../ViewManager.h"
#include "../pluginsystem/IKonsolePlugin.h"
#include "../pluginsystem/PluginManager.h"
#include "../profile/ProfileManager.h"
#include "../session/Session.h"
#include "../session/SessionController.h"
#include "../session/SessionManager.h"
#include "../session/VirtualSession.h"
#include "../terminalDisplay/TerminalDisplay.h"
#include "../tmux/TmuxCommand.h"
#include "../tmux/TmuxController.h"
#include "../tmux/TmuxControllerRegistry.h"
#include "../tmux/TmuxGateway.h"
#include "../tmux/TmuxLayoutManager.h"
#include "../tmux/TmuxLayoutParser.h"
#include "../tmux/TmuxPaneManager.h"
#include "../tmux/TmuxPaneOptions.h"
#include "../tmux/TmuxPaneStateRecovery.h"
#include "../tmux/TmuxPrefixPalette.h"
#include "../tmux/TmuxProcessBridge.h"
#include "../tmux/TmuxRshProcess.h"
#include "../tmux/TmuxTreeModel.h"
#include "../tmux/TmuxTreeSwitcher.h"
#include "../widgets/TabPageWidget.h"
#include "../widgets/ViewContainer.h"
#include "../widgets/ViewSplitter.h"

using namespace Konsole;

namespace
{
class SessionStateMainWindow : public MainWindow
{
public:
    void saveSessionState(KConfigGroup &group)
    {
        saveProperties(group);
    }

    void readSessionState(const KConfigGroup &group)
    {
        readProperties(group);
    }
};
}

void TmuxIntegrationTest::initTestCase()
{
    // Set the application name so isKonsolePart() and tab bar visibility
    // logic treat this test binary the same as the real kmux executable.
    QCoreApplication::setApplicationName(QStringLiteral("kmux"));
    QVERIFY(m_tmuxTmpDir.isValid());
}

void TmuxIntegrationTest::cleanupTestCase()
{
    // Each test uses its own -S socket, so there is no shared server to kill.
}

void TmuxIntegrationTest::cleanup()
{
    // Sweep stray top-level MainWindows so findOtherMainWindow() in the next
    // test doesn't latch onto one leaked by a prior test's Application.
    const auto widgets = QApplication::topLevelWidgets();
    for (QWidget *w : widgets) {
        if (qobject_cast<MainWindow *>(w)) {
            w->deleteLater();
        }
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

void TmuxIntegrationTest::testTmuxControlModeExitCleanup()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // Use TmuxProcessBridge to start tmux -C new-session "sleep 1 && exit 0"
    auto *mw = new MainWindow();
    QPointer<MainWindow> mwGuard(mw);
    ViewManager *vm = mw->viewManager();

    const QString socketPath = m_tmuxTmpDir.path() + QStringLiteral("/tmux-exit-cleanup");
    auto *bridge = new TmuxProcessBridge(vm, mw);
    QVERIFY(bridge->start(tmuxPath, {QStringLiteral("-S"), socketPath}, {QStringLiteral("new-session"), QStringLiteral("sleep 1 && exit 0")}));

    QPointer<TabbedViewContainer> container = vm->activeContainer();
    QVERIFY(container);

    // Wait for tmux control mode to create virtual pane tab(s)
    QTRY_VERIFY_WITH_TIMEOUT(container && container->count() >= 1, 10000);

    // Wait for tmux to exit — the window may close and delete itself
    QTRY_VERIFY_WITH_TIMEOUT(!mwGuard || !container || container->count() == 0, 15000);

    // If the window is still alive, clean up
    delete mwGuard.data();
}

void TmuxIntegrationTest::testClosePaneTabThenGatewayTab()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // Use TmuxProcessBridge to start tmux -C new-session "sleep 30"
    auto *mw = new MainWindow();
    QPointer<MainWindow> mwGuard(mw);
    ViewManager *vm = mw->viewManager();

    const QString socketPath = m_tmuxTmpDir.path() + QStringLiteral("/tmux-close-pane");
    auto *bridge = new TmuxProcessBridge(vm, mw);
    QVERIFY(bridge->start(tmuxPath, {QStringLiteral("-S"), socketPath}, {QStringLiteral("new-session"), QStringLiteral("sleep 30")}));

    QPointer<TabbedViewContainer> container = vm->activeContainer();
    QVERIFY(container);

    // Wait for tmux control mode to create virtual pane tab(s)
    QTRY_VERIFY_WITH_TIMEOUT(container && container->count() >= 1, 10000);

    // Find the pane session (all sessions are pane sessions with TmuxProcessBridge)
    Session *paneSession = nullptr;
    const auto sessions = vm->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    // Close the pane tab (like clicking the tab close icon)
    paneSession->closeInNormalWay();

    // Wait for everything to tear down — the window may close and delete itself
    QTRY_VERIFY_WITH_TIMEOUT(!mwGuard, 10000);

    delete mwGuard.data();
}

void TmuxIntegrationTest::testTmuxControlModeAttach()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 30"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Close the pane tab, then destroy the bridge
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    paneSession->closeInNormalWay();

    // Wait for everything to tear down
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxTwoPaneSplitAttach()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 30")), TmuxTestFixture::pane(QStringLiteral("sleep 30"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto layoutSpec = TmuxTestFixture::horizontal({TmuxTestFixture::pane(), TmuxTestFixture::pane()});

    TmuxTestFixture::applyKonsoleLayout(layoutSpec, attach.mw->viewManager());
    TmuxTestFixture::assertKonsoleLayout(layoutSpec, attach.mw->viewManager());

    // Clean up: close pane sessions, then destroy the bridge
    const auto sessions = attach.mw->viewManager()->sessions();
    for (Session *s : sessions) {
        s->closeInNormalWay();
    }

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testWorkspaceSaveBeforeTmuxHandshake()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto window = std::make_unique<SessionStateMainWindow>();
    auto *bridge = new TmuxProcessBridge(window->viewManager(), window.get());
    QVERIFY(bridge->start(tmuxPath,
                          {QStringLiteral("-S"), ctx.socketPath},
                          {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), ctx.sessionName}));
    QCOMPARE(bridge->controller()->sessionId(), -1);

    // Session managers can request the first save before tmux replies, including
    // while an SSH password prompt is still waiting on the launching terminal.
    QTest::failOnWarning("Could not save tmux reboot state: the live workspace snapshot is incomplete");
    KConfig config(m_tmuxTmpDir.path() + QStringLiteral("/pre-handshake-sessionrc"), KConfig::SimpleConfig);
    KConfigGroup group(&config, QStringLiteral("Window1"));
    window->saveSessionState(group);
    QVERIFY(!group.hasKey("TmuxRestoreState"));
    QCOMPARE(group.readEntry("Tabs", QByteArray()), QByteArrayLiteral("[]"));
    QVERIFY(!group.hasKey("Sessions"));

    QTRY_VERIFY_WITH_TIMEOUT(bridge->controller()->workspaceSnapshot().isValid(), 10000);
    window->saveSessionState(group);
    const auto state = TmuxRestoreState::fromJson(group.readEntry("TmuxRestoreState", QByteArray()));
    QVERIFY(state.has_value());
    QCOMPARE(state->workspace.sessionName, ctx.sessionName);
    QVERIFY(!group.hasKey("Tabs"));
}

void TmuxIntegrationTest::testWorkspaceRestoreAfterTmuxServerLoss()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto runTmux = [&](const QStringList &command, QString *output = nullptr) {
        QProcess process;
        QStringList arguments{QStringLiteral("-S"), ctx.socketPath};
        arguments.append(command);
        process.start(tmuxPath, arguments);
        if (!process.waitForFinished(5000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
            return false;
        }
        if (output) {
            *output = QString::fromUtf8(process.readAllStandardOutput());
        }
        return true;
    };

    const QString firstDirectory = m_tmuxTmpDir.path() + QStringLiteral("/restore first\nline");
    const QString secondDirectory = m_tmuxTmpDir.path() + QStringLiteral("/restore's second");
    const QString thirdDirectory = m_tmuxTmpDir.path() + QStringLiteral("/restore-third");
    QVERIFY(QDir().mkpath(firstDirectory));
    QVERIFY(QDir().mkpath(secondDirectory));
    QVERIFY(QDir().mkpath(thirdDirectory));

    QString paneOutput;
    QVERIFY(runTmux({QStringLiteral("list-panes"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-F"), QStringLiteral("#{pane_id}")}, &paneOutput));
    const QStringList originalPaneIds = paneOutput.trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QCOMPARE(originalPaneIds.size(), 2);
    QVERIFY(runTmux({QStringLiteral("respawn-pane"),
                     QStringLiteral("-k"),
                     QStringLiteral("-c"),
                     firstDirectory,
                     QStringLiteral("-t"),
                     originalPaneIds.at(0),
                     QStringLiteral("sleep 60")}));
    QVERIFY(runTmux({QStringLiteral("respawn-pane"),
                     QStringLiteral("-k"),
                     QStringLiteral("-c"),
                     secondDirectory,
                     QStringLiteral("-t"),
                     originalPaneIds.at(1),
                     QStringLiteral("sleep 60")}));
    QVERIFY(runTmux({QStringLiteral("rename-window"), QStringLiteral("-t"), ctx.sessionName + QStringLiteral(":0"), QStringLiteral("editor's desk")}));
    QVERIFY(runTmux({QStringLiteral("move-window"),
                     QStringLiteral("-s"),
                     ctx.sessionName + QStringLiteral(":0"),
                     QStringLiteral("-t"),
                     ctx.sessionName + QStringLiteral(":4")}));
    QVERIFY(runTmux({QStringLiteral("new-window"),
                     QStringLiteral("-d"),
                     QStringLiteral("-t"),
                     ctx.sessionName + QStringLiteral(":7"),
                     QStringLiteral("-n"),
                     QStringLiteral("logs; safe"),
                     QStringLiteral("-c"),
                     thirdDirectory,
                     QStringLiteral("sleep 60")}));

    auto *sourceWindow = new SessionStateMainWindow();
    auto *sourceBridge = new TmuxProcessBridge(sourceWindow->viewManager(), sourceWindow);
    QVERIFY(sourceBridge->start(tmuxPath,
                                {QStringLiteral("-S"), ctx.socketPath},
                                {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), ctx.sessionName}));
    QTRY_VERIFY_WITH_TIMEOUT(sourceWindow->viewManager()->activeContainer()->count() >= 1, 10000);
    TmuxController *sourceController = sourceBridge->controller();
    QVERIFY(sourceController);
    QTRY_VERIFY_WITH_TIMEOUT(sourceController->workspaceSnapshot().isValid() && sourceController->workspaceSnapshot().windows.size() == 2, 10000);
    sourceController->restoreActiveWindowIndex(4);
    QCOMPARE(sourceController->activeWindowIndex(), 4);
    KConfig sessionConfig(m_tmuxTmpDir.path() + QStringLiteral("/workspace-restore-sessionrc"), KConfig::SimpleConfig);
    KConfigGroup sessionGroup(&sessionConfig, QStringLiteral("Window1"));
    sourceWindow->saveSessionState(sessionGroup);
    QVERIFY(sessionGroup.hasKey("TmuxRestoreState"));
    QVERIFY(!sessionGroup.hasKey("Tabs"));
    QVERIFY(!sessionGroup.hasKey("Sessions"));
    sessionConfig.sync();

    KConfig globalConfig(m_tmuxTmpDir.path() + QStringLiteral("/workspace-restore-globalrc"), KConfig::SimpleConfig);
    SessionManager::instance()->saveSessions(&globalConfig);
    QCOMPARE(KConfigGroup(&globalConfig, QStringLiteral("Number")).readEntry("NumberOfSessions", -1), 0);

    const std::optional<TmuxRestoreState> persistedState = TmuxRestoreState::fromJson(sessionGroup.readEntry("TmuxRestoreState", QByteArray()));
    QVERIFY(persistedState.has_value());
    QCOMPARE(persistedState->tmuxPath, tmuxPath);
    QCOMPARE(persistedState->tmuxArgs, QStringList({QStringLiteral("-S"), ctx.socketPath}));
    QCOMPARE(persistedState->activeWindowIndex, 4);
    const TmuxWorkspaceSnapshot snapshot = persistedState->workspace;
    QVERIFY(snapshot.serverPid > 0);
    QCOMPARE(snapshot.windows.at(0).panes.size(), 2);
    QCOMPARE(snapshot.windows.at(0).index, 4);
    QCOMPARE(snapshot.windows.at(1).index, 7);
    QCOMPARE(snapshot.windows.at(0).name, QStringLiteral("editor's desk"));
    QCOMPARE(snapshot.windows.at(1).name, QStringLiteral("logs; safe"));

    bool warmFinished = false;
    TmuxController::WorkspaceRestoreResult warmResult = TmuxController::WorkspaceRestoreResult::Failed;
    sourceController->restoreWorkspace(snapshot, QStringLiteral("unused-warm-token"), [&](TmuxController::WorkspaceRestoreResult result, const QString &) {
        warmResult = result;
        warmFinished = true;
    });
    QTRY_VERIFY_WITH_TIMEOUT(warmFinished, 5000);
    QCOMPARE(warmResult, TmuxController::WorkspaceRestoreResult::WarmReattach);

    delete sourceWindow;
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(runTmux({QStringLiteral("kill-server")}));
    QVERIFY(QDir(secondDirectory).removeRecursively());

    const QString launchToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto *restoredWindow = new SessionStateMainWindow();
    QPointer<MainWindow> restoredWindowGuard(restoredWindow);
    restoredWindow->readSessionState(sessionGroup);
    QVERIFY(restoredWindow->tmuxRestoreState().has_value());
    auto *restoredBridge = new TmuxProcessBridge(restoredWindow->viewManager(), restoredWindow);
    QVERIFY(restoredBridge->start(tmuxPath,
                                  {QStringLiteral("-S"), ctx.socketPath},
                                  {QStringLiteral("new-session"),
                                   QStringLiteral("-A"),
                                   QStringLiteral("-e"),
                                   QStringLiteral("KMUX_RESTORE_LAUNCH=") + launchToken,
                                   QStringLiteral("-s"),
                                   ctx.sessionName}));
    QTRY_VERIFY_WITH_TIMEOUT(restoredBridge->controller()->sessionId() >= 0 && restoredWindow->viewManager()->activeContainer()->count() >= 1, 10000);

    // Plasma can restore multiple kmux MainWindows that were detached views
    // of the same tmux session. Start a sibling before either restore begins
    // to exercise the tmux-side atomic ownership and peer-wait path.
    const QString peerLaunchToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto *peerWindow = new SessionStateMainWindow();
    QPointer<MainWindow> peerWindowGuard(peerWindow);
    peerWindow->readSessionState(sessionGroup);
    auto *peerBridge = new TmuxProcessBridge(peerWindow->viewManager(), peerWindow);
    QVERIFY(peerBridge->start(tmuxPath,
                              {QStringLiteral("-S"), ctx.socketPath},
                              {QStringLiteral("new-session"),
                               QStringLiteral("-A"),
                               QStringLiteral("-e"),
                               QStringLiteral("KMUX_RESTORE_LAUNCH=") + peerLaunchToken,
                               QStringLiteral("-s"),
                               ctx.sessionName}));
    QTRY_VERIFY_WITH_TIMEOUT(peerBridge->controller()->sessionId() >= 0 && peerWindow->viewManager()->activeContainer()->count() >= 1, 10000);

    bool coldFinished = false;
    QString restoreError;
    TmuxController::WorkspaceRestoreResult coldResult = TmuxController::WorkspaceRestoreResult::Failed;
    restoredBridge->controller()->restoreWorkspace(snapshot, launchToken, [&](TmuxController::WorkspaceRestoreResult result, const QString &error) {
        coldResult = result;
        restoreError = error;
        coldFinished = true;
    });
    bool peerFinished = false;
    QString peerRestoreError;
    TmuxController::WorkspaceRestoreResult peerResult = TmuxController::WorkspaceRestoreResult::Failed;
    peerBridge->controller()->restoreWorkspace(snapshot, peerLaunchToken, [&](TmuxController::WorkspaceRestoreResult result, const QString &error) {
        peerResult = result;
        peerRestoreError = error;
        peerFinished = true;
    });
    QTRY_VERIFY_WITH_TIMEOUT(coldFinished && peerFinished, 20000);
    QCOMPARE(restoreError, QString());
    QCOMPARE(peerRestoreError, QString());
    QCOMPARE(coldResult, TmuxController::WorkspaceRestoreResult::ColdRestore);
    QCOMPARE(peerResult, TmuxController::WorkspaceRestoreResult::ColdRestore);

    TmuxController *restoredController = restoredBridge->controller();
    QTRY_VERIFY_WITH_TIMEOUT(restoredController->workspaceSnapshot().isValid() && restoredController->workspaceSnapshot().windows.size() == 2, 10000);
    const TmuxWorkspaceSnapshot restored = restoredController->workspaceSnapshot();
    QVERIFY(restored.serverPid > 0);
    QVERIFY(restored.serverPid != snapshot.serverPid);
    QCOMPARE(restored.windows.at(0).name, snapshot.windows.at(0).name);
    QCOMPARE(restored.windows.at(1).name, snapshot.windows.at(1).name);
    QCOMPARE(restored.windows.at(0).panes.size(), snapshot.windows.at(0).panes.size());
    QCOMPARE(restored.windows.at(1).panes.size(), snapshot.windows.at(1).panes.size());
    QCOMPARE(restored.windows.at(0).panes.at(0).workingDirectory, firstDirectory);
    QVERIFY(restored.windows.at(0).panes.at(1).workingDirectory != secondDirectory);
    QVERIFY(QFileInfo::exists(restored.windows.at(0).panes.at(1).workingDirectory));
    QCOMPARE(restored.windows.at(1).panes.at(0).workingDirectory, thirdDirectory);

    const auto savedLayout = TmuxLayoutParser::parse(snapshot.windows.at(0).layout);
    const auto restoredLayout = TmuxLayoutParser::parse(restored.windows.at(0).layout);
    QVERIFY(savedLayout.has_value());
    QVERIFY(restoredLayout.has_value());
    QCOMPARE(restoredLayout->type, savedLayout->type);

    QString commands;
    QVERIFY(runTmux({QStringLiteral("list-panes"),
                     QStringLiteral("-s"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_current_command}")},
                    &commands));
    const QStringList restoredCommands = commands.trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QCOMPARE(restoredCommands.size(), 3);
    QVERIFY2(!restoredCommands.contains(QStringLiteral("sleep")), "cold restore must not rerun saved foreground commands");

    restoredController->restrictToWindowIndexes(persistedState->visibleWindowIndexes);
    restoredController->restoreActiveWindowIndex(persistedState->activeWindowIndex);
    QCOMPARE(restoredController->activeWindowIndex(), restored.windows.at(0).index);

    // Detached kmux windows save the old tmux index as their membership
    // identity. Cold restore may assign new indexes, so verify that filtering
    // translates the saved identity to the corresponding rebuilt window.
    restoredController->restrictToWindowIndexes({7});
    QCOMPARE(restoredController->windowCount(), 1);
    const int visibleWindowId = restoredController->windowToTabIndex().firstKey();
    const auto visibleWindow = std::find_if(restored.windows.cbegin(), restored.windows.cend(), [visibleWindowId](const TmuxWindowSnapshot &window) {
        return window.windowId == visibleWindowId;
    });
    QVERIFY(visibleWindow != restored.windows.cend());
    QCOMPARE(visibleWindow->name, QStringLiteral("logs; safe"));

    TmuxController *peerController = peerBridge->controller();
    peerController->restrictToWindowIndexes({4});
    QCOMPARE(peerController->windowCount(), 1);
    const int peerVisibleWindowId = peerController->windowToTabIndex().firstKey();
    const auto peerVisibleWindow = std::find_if(restored.windows.cbegin(), restored.windows.cend(), [peerVisibleWindowId](const TmuxWindowSnapshot &window) {
        return window.windowId == peerVisibleWindowId;
    });
    QVERIFY(peerVisibleWindow != restored.windows.cend());
    QCOMPARE(peerVisibleWindow->name, QStringLiteral("editor's desk"));

    delete peerWindowGuard.data();
    delete restoredWindowGuard.data();
}

// Helper: read all visible text from a Session's screen
static QString readSessionScreenText(Session *session)
{
    ScreenWindow *window = session->emulation()->createWindow();
    Screen *screen = window->screen();

    int lines = screen->getLines();
    int columns = screen->getColumns();

    screen->setSelectionStart(0, 0, false);
    screen->setSelectionEnd(columns, lines - 1, false);
    return screen->selectedText(Screen::PlainText);
    // Don't delete window — Emulation::~Emulation owns it via _windows list
}

static QList<int> kmuxWindowOrder(TmuxController *controller)
{
    QList<QPair<int, int>> indexedWindows;
    const auto &windowTabs = controller->windowToTabIndex();
    for (auto it = windowTabs.constBegin(); it != windowTabs.constEnd(); ++it) {
        indexedWindows.append(qMakePair(it.value(), it.key()));
    }
    std::sort(indexedWindows.begin(), indexedWindows.end());

    QList<int> windowIds;
    windowIds.reserve(indexedWindows.size());
    for (const auto &[tabIndex, windowId] : std::as_const(indexedWindows)) {
        Q_UNUSED(tabIndex)
        windowIds.append(windowId);
    }
    return windowIds;
}

static QList<int> tmuxWindowOrder(const QString &tmuxPath, const TmuxTestFixture::SessionContext &ctx)
{
    QProcess process;
    process.start(tmuxPath,
                  {QStringLiteral("-S"),
                   ctx.socketPath,
                   QStringLiteral("list-windows"),
                   QStringLiteral("-t"),
                   ctx.sessionName,
                   QStringLiteral("-F"),
                   QStringLiteral("#{window_index} #{window_id}")});
    if (!process.waitForFinished(5000) || process.exitCode() != 0) {
        return {};
    }

    QList<QPair<int, int>> indexedWindows;
    const QStringList lines = QString::fromUtf8(process.readAllStandardOutput()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (parts.size() != 2 || !parts[1].startsWith(QLatin1Char('@'))) {
            continue;
        }
        bool indexOk = false;
        bool idOk = false;
        const int index = parts[0].toInt(&indexOk);
        const int id = parts[1].mid(1).toInt(&idOk);
        if (indexOk && idOk) {
            indexedWindows.append(qMakePair(index, id));
        }
    }
    std::sort(indexedWindows.begin(), indexedWindows.end());

    QList<int> windowIds;
    windowIds.reserve(indexedWindows.size());
    for (const auto &[windowIndex, windowId] : std::as_const(indexedWindows)) {
        Q_UNUSED(windowIndex)
        windowIds.append(windowId);
    }
    return windowIds;
}

void TmuxIntegrationTest::testTmuxAttachContentRecovery()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Send a command with Unicode output
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("echo 'MARKER_START ★ Unicode → Test ✓ MARKER_END'"),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);

    // Wait for the command to execute
    QTest::qWait(500);

    // Now attach Konsole via -CC
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the pane session (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    // Wait a bit for capture-pane history to be injected
    QTest::qWait(2000);

    // Read the screen content
    QString screenText = readSessionScreenText(paneSession);

    QVERIFY2(screenText.contains(QStringLiteral("MARKER_START")),
             qPrintable(QStringLiteral("Pane screen should contain 'MARKER_START', got: ") + screenText));
    QVERIFY2(screenText.contains(QStringLiteral("MARKER_END")),
             qPrintable(QStringLiteral("Pane screen should contain 'MARKER_END', got: ") + screenText));

    // Cleanup: close pane sessions, then destroy the bridge
    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testKittyKeyboardPreservesScrollCommands()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    Session *session = attach.mw->viewManager()->sessions().first();
    QVERIFY(session);
    session->setKittyKeyboardEnabled(true);

    const QString inputFile = m_tmuxTmpDir.path() + QStringLiteral("/kitty-scroll-input.bin");
    QProcess startTui;
    startTui.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("seq 1 120; printf '\\033[>5u'; stty raw -echo; exec cat > %1").arg(inputFile),
                    QStringLiteral("Enter")});
    QVERIFY(startTui.waitForFinished(5000));
    QCOMPARE(startTui.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(inputFile), 5000);
    auto paneOption = [&]() {
        QProcess showOption;
        showOption.start(tmuxPath,
                         {QStringLiteral("-S"),
                          ctx.socketPath,
                          QStringLiteral("show-options"),
                          QStringLiteral("-pv"),
                          QStringLiteral("-t"),
                          ctx.sessionName,
                          QLatin1String(TmuxKittyKeyboardStateOption)});
        if (!showOption.waitForFinished(3000) || showOption.exitCode() != 0) {
            return QString();
        }
        return QString::fromUtf8(showOption.readAllStandardOutput()).trimmed();
    };
    QTRY_COMPARE_WITH_TIMEOUT(paneOption(), QStringLiteral("5/"), 10000);

    const auto views = session->views();
    QVERIFY(!views.isEmpty());
    TerminalDisplay *view = views.first();
    ScreenWindow *screenWindow = view->screenWindow();
    QVERIFY(screenWindow);
    QTRY_VERIFY_WITH_TIMEOUT(screenWindow->currentLine() > 0, 10000);
    const int bottomLine = screenWindow->currentLine();

    auto readInput = [&]() {
        QFile file(inputFile);
        if (!file.open(QIODevice::ReadOnly)) {
            return QByteArray();
        }
        return file.readAll();
    };

    // Scroll commands must still act on the view with Kitty reporting active.
    QTest::keyClick(view, Qt::Key_PageUp, Qt::ShiftModifier);
    QTRY_VERIFY_WITH_TIMEOUT(screenWindow->currentLine() < bottomLine, 5000);
    QTest::keyClick(view, Qt::Key_PageDown, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(screenWindow->currentLine(), bottomLine, 5000);

    // A subsequent application key proves both encoding and absence of leaked
    // scroll-key bytes through the real tmux input path.
    QTest::keyClick(view, Qt::Key_Return, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(readInput(), QByteArray("\033[13;2u"), 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testKittyKeyboardStateSurvivesFreshAttach()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult firstAttach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, firstAttach);
    Session *firstSession = firstAttach.mw->viewManager()->sessions().first();
    QVERIFY(firstSession);
    firstSession->setKittyKeyboardEnabled(true);

    QProcess readyCommand;
    readyCommand.start(tmuxPath,
                       {QStringLiteral("-S"),
                        ctx.socketPath,
                        QStringLiteral("send-keys"),
                        QStringLiteral("-t"),
                        ctx.sessionName,
                        QStringLiteral("echo KITTY_STATE_READY"),
                        QStringLiteral("Enter")});
    QVERIFY(readyCommand.waitForFinished(5000));
    QCOMPARE(readyCommand.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(firstSession).contains(QStringLiteral("KITTY_STATE_READY")), 10000);

    const QString inputFile = m_tmuxTmpDir.path() + QStringLiteral("/kitty-keyboard-input.bin");
    QProcess startTui;
    startTui.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("printf '\\033[>5u'; stty raw -echo; exec cat >> %1").arg(inputFile),
                    QStringLiteral("Enter")});
    QVERIFY(startTui.waitForFinished(5000));
    QCOMPARE(startTui.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(inputFile), 5000);

    auto paneOption = [&]() {
        QProcess showOption;
        showOption.start(tmuxPath,
                         {QStringLiteral("-S"),
                          ctx.socketPath,
                          QStringLiteral("show-options"),
                          QStringLiteral("-pv"),
                          QStringLiteral("-t"),
                          ctx.sessionName,
                          QLatin1String(TmuxKittyKeyboardStateOption)});
        if (!showOption.waitForFinished(3000) || showOption.exitCode() != 0) {
            return QString();
        }
        return QString::fromUtf8(showOption.readAllStandardOutput()).trimmed();
    };
    QTRY_COMPARE_WITH_TIMEOUT(paneOption(), QStringLiteral("5/"), 10000);

    const QByteArray shiftReturn("\033[13;2u");
    const auto firstViews = firstSession->views();
    QVERIFY(!firstViews.isEmpty());
    QTest::keyClick(firstViews.first(), Qt::Key_Return, Qt::ShiftModifier);

    auto readInput = [&]() {
        QFile file(inputFile);
        if (!file.open(QIODevice::ReadOnly)) {
            return QByteArray();
        }
        return file.readAll();
    };
    QTRY_COMPARE_WITH_TIMEOUT(readInput(), shiftReturn, 10000);

    delete firstAttach.mw.data();
    QTRY_VERIFY_WITH_TIMEOUT(firstAttach.mw.isNull(), 5000);

    TmuxTestFixture::AttachResult secondAttach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, secondAttach);
    Session *secondSession = secondAttach.mw->viewManager()->sessions().first();
    QVERIFY(secondSession);
    secondSession->setKittyKeyboardEnabled(true);
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(secondSession).contains(QStringLiteral("KITTY_STATE_READY")), 10000);

    const auto secondViews = secondSession->views();
    QVERIFY(!secondViews.isEmpty());
    QTest::keyClick(secondViews.first(), Qt::Key_Return, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(readInput(), shiftReturn + shiftReturn, 10000);

    delete secondAttach.mw.data();
}

void TmuxIntegrationTest::testKittyKeyboardStateSurvivesFreshAttachWithBlankScreen()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    const QString inputFile = m_tmuxTmpDir.path() + QStringLiteral("/blank-kitty-keyboard-input.bin");
    const QString tuiCommand = QStringLiteral("bash -c \"read; printf '\\033[?1049h\\033[>5u\\033[2J\\033[H'; stty raw -echo; exec cat >> %1\"").arg(inputFile);

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(tuiCommand, tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult firstAttach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, firstAttach);
    Session *firstSession = firstAttach.mw->viewManager()->sessions().first();
    QVERIFY(firstSession);
    firstSession->setKittyKeyboardEnabled(true);

    QProcess startTui;
    startTui.start(tmuxPath,
                   {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("send-keys"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("Enter")});
    QVERIFY(startTui.waitForFinished(5000));
    QCOMPARE(startTui.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(inputFile), 5000);

    auto paneOption = [&]() {
        QProcess showOption;
        showOption.start(tmuxPath,
                         {QStringLiteral("-S"),
                          ctx.socketPath,
                          QStringLiteral("show-options"),
                          QStringLiteral("-pv"),
                          QStringLiteral("-t"),
                          ctx.sessionName,
                          QLatin1String(TmuxKittyKeyboardStateOption)});
        if (!showOption.waitForFinished(3000) || showOption.exitCode() != 0) {
            return QString();
        }
        return QString::fromUtf8(showOption.readAllStandardOutput()).trimmed();
    };
    QTRY_COMPARE_WITH_TIMEOUT(paneOption(), QStringLiteral("/5"), 10000);

    QProcess capturePane;
    capturePane.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctx.socketPath,
                       QStringLiteral("capture-pane"),
                       QStringLiteral("-p"),
                       QStringLiteral("-J"),
                       QStringLiteral("-e"),
                       QStringLiteral("-t"),
                       ctx.sessionName,
                       QStringLiteral("-S"),
                       QStringLiteral("-")});
    QVERIFY(capturePane.waitForFinished(5000));
    QCOMPARE(capturePane.exitCode(), 0);
    const QByteArray capturedScreen = capturePane.readAllStandardOutput();
    QVERIFY2(capturedScreen.trimmed().isEmpty(), qPrintable(QString::fromLatin1(capturedScreen.toHex(' '))));

    const QByteArray shiftReturn("\033[13;2u");
    const auto firstViews = firstSession->views();
    QVERIFY(!firstViews.isEmpty());
    QTest::keyClick(firstViews.first(), Qt::Key_Return, Qt::ShiftModifier);

    auto readInput = [&]() {
        QFile file(inputFile);
        if (!file.open(QIODevice::ReadOnly)) {
            return QByteArray();
        }
        return file.readAll();
    };
    QTRY_COMPARE_WITH_TIMEOUT(readInput(), shiftReturn, 10000);

    delete firstAttach.mw.data();
    QTRY_VERIFY_WITH_TIMEOUT(firstAttach.mw.isNull(), 5000);

    TmuxTestFixture::AttachResult secondAttach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, secondAttach);
    Session *secondSession = secondAttach.mw->viewManager()->sessions().first();
    QVERIFY(secondSession);
    secondSession->setKittyKeyboardEnabled(true);

    // A blank capture has no text to signal readiness. Wait for recovery to
    // restore the alternate screen before testing its keyboard state.
    QTRY_VERIFY_WITH_TIMEOUT(!secondSession->isPrimaryScreen(), 10000);

    const auto secondViews = secondSession->views();
    QVERIFY(!secondViews.isEmpty());
    QTest::keyClick(secondViews.first(), Qt::Key_Return, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(readInput(), shiftReturn + shiftReturn, 10000);

    delete secondAttach.mw.data();
}

// Covers the pause -> resume round trip behind the suspend fix. When tmux pauses
// a pane (control-mode flow control — what happens once kmux enables pause-after
// and the client falls behind during a suspend), kmux must resume the pane and
// resync it, not leave it paused forever (TmuxController::onPanePaused).
//
// We pause the pane for real through kmux's own control connection, produce
// output the paused pane drops, then deliver the %pause to the gateway the way
// tmux would asynchronously after a suspend. Hold the controller's pause handler
// during setup: tmux 3.8 delivers the acknowledgement outside the response block,
// so the production handler would otherwise resume before we produce output.
// onPanePaused must then (a) resync, recovering the output dropped while paused —
// only capture-pane can, the live stream dropped it — and (b) resume the pane so
// new output flows again.
void TmuxIntegrationTest::testTmuxPauseResumeRoundTrip()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 6);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto sendKeys = [&](const QString &keys) {
        QProcess p;
        p.start(tmuxPath,
                {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("send-keys"), QStringLiteral("-t"), ctx.sessionName, keys, QStringLiteral("Enter")});
        QVERIFY(p.waitForFinished(5000));
        QCOMPARE(p.exitCode(), 0);
    };

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    Session *paneSession = sessions.first();
    QVERIFY(paneSession);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    TmuxGateway *gateway = controller->gateway();
    QVERIFY(gateway);
    const int paneId = controller->paneIdForSession(paneSession);
    QVERIFY(paneId >= 0);

    // Sanity: kmux is attached and live output reaches the pane.
    sendKeys(QStringLiteral("echo BEFORE_RT_MARKER"));
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(paneSession).contains(QStringLiteral("BEFORE_RT_MARKER")), 10000);

    // Keep output delivery connected while deferring only automatic recovery.
    QVERIFY(QObject::disconnect(gateway, &TmuxGateway::panePaused, controller, nullptr));
    QSignalSpy pausedSpy(gateway, &TmuxGateway::panePaused);
    bool pauseFinished = false;
    bool pauseSucceeded = false;
    QString pauseResponse;
    gateway->sendCommand(TmuxCommand(QStringLiteral("refresh-client"))
                             .flag(QStringLiteral("-A"))
                             .singleQuotedArg(QLatin1Char('%') + QString::number(paneId) + QStringLiteral(":pause")),
                         [&](bool success, const QString &response) {
                             pauseSucceeded = success;
                             pauseResponse = response;
                             pauseFinished = true;
                         });
    QTRY_VERIFY_WITH_TIMEOUT(pauseFinished, 5000);
    QVERIFY(pauseSucceeded);
    // Older tmux returns %pause as response data; newer tmux emits a signal.
    const QString pauseNotification = QStringLiteral("%pause %") + QString::number(paneId);
    QTRY_VERIFY_WITH_TIMEOUT(pauseResponse.contains(pauseNotification) || !pausedSpy.isEmpty(), 5000);
    if (!pausedSpy.isEmpty()) {
        QCOMPARE(pausedSpy.first().first().toInt(), paneId);
    }

    // Output produced now is withheld by the paused pane and dropped from the
    // live stream — confirm it does not reach kmux.
    sendKeys(QStringLiteral("echo DROPPED_WHILE_PAUSED_MARKER"));
    QTest::qWait(1000);
    QVERIFY2(!readSessionScreenText(paneSession).contains(QStringLiteral("DROPPED_WHILE_PAUSED_MARKER")),
             "output on a paused pane should not reach kmux via the live stream");

    // Deliver the %pause to kmux as tmux would asynchronously after a suspend.
    // This drives onPanePaused: resume (refresh-client -A %id:continue) + resync.
    QVERIFY(QObject::connect(gateway, SIGNAL(panePaused(int)), controller, SLOT(onPanePaused(int))));
    gateway->processLine(QByteArray("%pause %") + QByteArray::number(paneId));

    // (a) The resync recovers the output dropped while paused.
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(paneSession).contains(QStringLiteral("DROPPED_WHILE_PAUSED_MARKER")), 15000);
    // (b) The pane is live again: new output flows.
    sendKeys(QStringLiteral("echo AFTER_RT_MARKER"));
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(paneSession).contains(QStringLiteral("AFTER_RT_MARKER")), 15000);

    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

// The pause -> resume round trip for a full-screen TUI (alternate screen) — the
// realistic "frozen vim/htop after suspend" case. It exercises the alt-screen
// branch of the resync: capturePaneHistory must re-enter the alternate screen and
// repaint the captured frame, or the TUI comes back blank/garbled after resume.
void TmuxIntegrationTest::testTmuxPauseResumeRoundTripTui()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 6);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto sendKeys = [&](const QString &keys) {
        QProcess p;
        p.start(tmuxPath,
                {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("send-keys"), QStringLiteral("-t"), ctx.sessionName, keys, QStringLiteral("Enter")});
        QVERIFY(p.waitForFinished(5000));
        QCOMPARE(p.exitCode(), 0);
    };

    // Enter the alternate screen and paint an initial frame, like a live TUI. We
    // do NOT exec-replace the shell, so it stays on the alt screen and we can
    // repaint it while paused.
    sendKeys(QStringLiteral("printf '\\033[?1049h\\033[2J\\033[3;1HTUI_BEFORE_MARKER'"));
    QTest::qWait(500);

    // Sanity: the pane really is on the alternate screen (the test premise).
    QProcess altCheck;
    altCheck.start(tmuxPath,
                   {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("display-message"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-p"),
                    QStringLiteral("#{alternate_on}")});
    QVERIFY(altCheck.waitForFinished(5000));
    QCOMPARE(QString::fromUtf8(altCheck.readAllStandardOutput()).trimmed(), QStringLiteral("1"));

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    Session *paneSession = sessions.first();
    QVERIFY(paneSession);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    TmuxGateway *gateway = controller->gateway();
    QVERIFY(gateway);
    const int paneId = controller->paneIdForSession(paneSession);
    QVERIFY(paneId >= 0);

    // kmux recovered the TUI's current frame on attach.
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(paneSession).contains(QStringLiteral("TUI_BEFORE_MARKER")), 10000);
    // Initial size negotiation grows the six-row fixture to the kmux frame.
    // A resize can discard an alternate-screen frame, so finish it before
    // drawing the output whose recovery this test checks.
    QTRY_VERIFY_WITH_TIMEOUT(paneSession->emulation()->lineCount() > 6, 10000);

    // Pause the pane, then repaint the TUI frame — the paused pane withholds it,
    // so it must not reach kmux via the live stream.
    QVERIFY(QObject::disconnect(gateway, &TmuxGateway::panePaused, controller, nullptr));
    QSignalSpy pausedSpy(gateway, &TmuxGateway::panePaused);
    bool pauseFinished = false;
    bool pauseSucceeded = false;
    QString pauseResponse;
    gateway->sendCommand(TmuxCommand(QStringLiteral("refresh-client"))
                             .flag(QStringLiteral("-A"))
                             .singleQuotedArg(QLatin1Char('%') + QString::number(paneId) + QStringLiteral(":pause")),
                         [&](bool success, const QString &response) {
                             pauseSucceeded = success;
                             pauseResponse = response;
                             pauseFinished = true;
                         });
    QTRY_VERIFY_WITH_TIMEOUT(pauseFinished, 5000);
    QVERIFY(pauseSucceeded);
    const QString pauseNotification = QStringLiteral("%pause %") + QString::number(paneId);
    QTRY_VERIFY_WITH_TIMEOUT(pauseResponse.contains(pauseNotification) || !pausedSpy.isEmpty(), 5000);
    if (!pausedSpy.isEmpty()) {
        QCOMPARE(pausedSpy.first().first().toInt(), paneId);
    }
    sendKeys(QStringLiteral("printf '\\033[5;1HTUI_AFTER_MARKER'"));
    QTest::qWait(1000);
    QVERIFY2(!readSessionScreenText(paneSession).contains(QStringLiteral("TUI_AFTER_MARKER")),
             "alt-screen repaint while paused must not reach kmux via the live stream");

    // Deliver the %pause as tmux would asynchronously after a suspend, driving
    // onPanePaused (resume + resync).
    QVERIFY(QObject::connect(gateway, SIGNAL(panePaused(int)), controller, SLOT(onPanePaused(int))));
    gateway->processLine(QByteArray("%pause %") + QByteArray::number(paneId));

    // The resync re-enters the alt screen and repaints the captured frame, so the
    // content the TUI drew while paused lands on the active (alt) screen — not
    // behind a blank one (the alt-screen recovery bug). readSessionScreenText
    // reads the active screen, so seeing the marker means the frame is on the alt
    // screen where the live TUI is.
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(paneSession).contains(QStringLiteral("TUI_AFTER_MARKER")), 15000);

    // ...and the pane is live again: a further repaint flows through (it would be
    // dropped if the pane were still paused).
    sendKeys(QStringLiteral("printf '\\033[7;1HTUI_RESUMED_MARKER'"));
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(paneSession).contains(QStringLiteral("TUI_RESUMED_MARKER")), 15000);

    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxAttachComplexPromptRecovery()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Set a complex PS1 prompt with ANSI colors and Unicode
    QProcess sendPS1;
    sendPS1.start(tmuxPath,
                  {QStringLiteral("-S"),
                   ctx.socketPath,
                   QStringLiteral("send-keys"),
                   QStringLiteral("-t"),
                   ctx.sessionName,
                   QStringLiteral("PS1='\\[\\033[36m\\][\\t] [\\u@\\h \\w] "
                                  "\\[\\033[33m\\]"
                                  "────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────"
                                  "────────────────────────────── \\[\\033[35m\\]\\s \\V  \\[\\033[32m\\]→ \\[\\033[0m\\]'"),
                   QStringLiteral("Enter")});
    QVERIFY(sendPS1.waitForFinished(5000));
    QCOMPARE(sendPS1.exitCode(), 0);

    // Wait for prompt to render
    QTest::qWait(500);

    // Run a command so we have some content. Print enough lines below the
    // marker that bash's SIGWINCH prompt redraw (which sends \033M\033[K for
    // each wrapped row of the 28-column PS1) doesn't erase it inside tmux
    // itself when kmux grows the window to 90x34.
    QProcess sendCmd;
    sendCmd.start(tmuxPath,
                  {QStringLiteral("-S"),
                   ctx.socketPath,
                   QStringLiteral("send-keys"),
                   QStringLiteral("-t"),
                   ctx.sessionName,
                   QStringLiteral("printf 'PROMPT_TEST_OUTPUT\\n\\n\\n\\n\\n\\n\\n\\n\\n\\n'"),
                   QStringLiteral("Enter")});
    QVERIFY(sendCmd.waitForFinished(5000));
    QCOMPARE(sendCmd.exitCode(), 0);

    // Wait for command to execute
    QTest::qWait(500);

    // Now attach Konsole via -CC
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the pane session (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    // Wait for capture-pane history to be injected
    QTest::qWait(2000);

    // Read the screen content
    QString screenText = readSessionScreenText(paneSession);

    QVERIFY2(screenText.contains(QStringLiteral("PROMPT_TEST_OUTPUT")),
             qPrintable(QStringLiteral("Pane screen should contain 'PROMPT_TEST_OUTPUT', got: ") + screenText));

    QVERIFY2(screenText.contains(QStringLiteral("→")),
             qPrintable(QStringLiteral("Pane screen should contain '→' from prompt, got: ") + screenText));

    QVERIFY2(screenText.contains(QStringLiteral("────")),
             qPrintable(QStringLiteral("Pane screen should contain '────' from prompt, got: ") + screenText));

    // Cleanup: close pane sessions, then destroy the bridge
    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

// Repro for: run a full-screen TUI (htop, vim, …) in a tmux pane, detach the
// kmux window, reattach — the TUI's screen comes back blank/garbled, as if only
// later diff frames were received and never the initial reference frame.
//
// Mechanism: for an alternate-screen pane, tmux's `capture-pane` returns the
// *alternate* screen contents (the TUI's current frame). On reattach,
// TmuxPaneStateRecovery injects that captured frame, then applyPaneState() emits
// `\033[?1049h` to enter the alternate screen — but entering the alt screen
// CLEARS it, so the just-injected reference frame is on the primary screen and
// the now-active alt screen is empty. The TUI's subsequent partial redraws
// (%output diffs) then paint onto a blank alt screen → corrupted display.
//
// We don't need htop: a bare alt-screen painter reproduces it. The pane enters
// the alt screen and writes a marker at a fixed row; after reattach the marker
// must be visible on the (active) screen readSessionScreenText reads.
void TmuxIntegrationTest::testTmuxAttachAlternateScreenRecovery()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Enter the alternate screen and paint a reference frame, then idle so the
    // pane stays in the alt screen (alternate_on=1) — exactly the state a live
    // htop/vim leaves the pane in. `exec sleep` keeps the alt screen up with no
    // further output (so recovery has only the captured frame to work from).
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("printf '\\033[?1049h\\033[3;1HALT_REFERENCE_FRAME_MARKER'; exec sleep 60"),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);
    QTest::qWait(500);

    // Sanity: tmux really has the pane on the alternate screen, and capture-pane
    // returns the reference frame. (If this fails the test premise is wrong.)
    QProcess altCheck;
    altCheck.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath,
                              QStringLiteral("display-message"), QStringLiteral("-t"), ctx.sessionName,
                              QStringLiteral("-p"), QStringLiteral("#{alternate_on}")});
    QVERIFY(altCheck.waitForFinished(5000));
    QCOMPARE(QString::fromUtf8(altCheck.readAllStandardOutput()).trimmed(), QStringLiteral("1"));

    // Now attach kmux via the control-mode bridge — triggers pane state recovery.
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    Session *paneSession = sessions.first();
    QVERIFY(paneSession);

    // After reattach the recovered screen must show the reference frame the TUI
    // had painted. The bug: it comes back blank (the captured alternate-screen
    // frame is lost during pane-state recovery), so this assertion fails — which
    // is the point of the repro.
    QTRY_VERIFY_WITH_TIMEOUT(
        readSessionScreenText(paneSession).contains(QStringLiteral("ALT_REFERENCE_FRAME_MARKER")),
        10000);

    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

// Repro for the "off-by-one row" bug seen on initial connect (diagnosed from a
// real kmux.tmux.bridge protocol log of a failing reattach):
//
// A TUI like Claude Code leaves the pane with its input line a few rows ABOVE
// the bottom (blank rows below it) and the cursor parked on that input line,
// with lots of scrollback above. On reattach kmux recovers via
// `capture-pane -p -J -e -S -`, which returns the FULL scrollback+screen — far
// more rows than the pane height. TmuxPaneStateRecovery injected those rows but
// first TRIMMED the trailing blank rows below the cursor; on an over-tall
// capture that shifted the input line down to the screen bottom, while
// applyPaneState() restored the cursor (by absolute positioning) to its
// original row. Result: the cursor sits several rows ABOVE the input line, so
// the live %output redraw (which Claude Code draws relative to the cursor)
// paints the input box around the cursor — the user's typed text lands on the
// box's top border instead of the input line.
//
// The user found Ctrl+Shift+K (clear-history-and-reset) fixes it: that resets
// the screen so cursor and content re-agree.
//
// This drives the real shape — over-tall capture, cursor parked above the
// bottom with blank rows below — through a real reattach and asserts the
// recovered input line lands on the cursor's row. Off-by-one ⇒ this fails.
void TmuxIntegrationTest::testTmuxAttachPrimaryScreenRowAlignment()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 90, 34);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto sendLine = [&](const QString &keys) {
        QProcess p;
        p.start(tmuxPath,
                {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("send-keys"),
                 QStringLiteral("-t"), ctx.sessionName, keys, QStringLiteral("Enter")});
        QVERIFY(p.waitForFinished(5000));
        QCOMPARE(p.exitCode(), 0);
    };

    // Fill the pane with far more scrollback than it is tall, so capture-pane
    // -S - returns an over-tall frame (history + screen).
    sendLine(QStringLiteral("for i in $(seq 1 100); do echo \"scrollback line $i\"; done"));
    QTest::qWait(500);

    // Now emulate a full-screen TUI (like the claude CLI) whose input line sits
    // a few rows ABOVE the bottom, with blank rows below it, and which holds the
    // cursor parked on that input line. This is the shape the recovery code
    // mishandled: the trailing blank rows below the cursor were trimmed from the
    // capture, so on an over-tall frame the input line was pushed down to the
    // very bottom while the cursor was restored (by absolute positioning) to its
    // original row — leaving the cursor several rows ABOVE the input line, so
    // typed input rendered on the wrong row (e.g. on a box border).
    //   \033[6A  : move cursor up 6 from the bottom prompt row
    //   \r\033[J : carriage-return, then clear to end of screen (blank rows below)
    //   print the input-line marker, then sleep to keep the cursor parked on it.
    sendLine(QStringLiteral("printf '\\033[6A\\r\\033[JBOXINPUTMARKER> '; sleep 600"));
    QTest::qWait(700);

    // tmux's authoritative cursor row + geometry for the pane (0-based).
    QProcess curCheck;
    curCheck.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("display-message"),
                              QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-p"),
                              QStringLiteral("#{cursor_y}|#{pane_height}|#{history_size}")});
    QVERIFY(curCheck.waitForFinished(5000));
    const QStringList curParts = QString::fromUtf8(curCheck.readAllStandardOutput()).trimmed().split(QLatin1Char('|'));
    QCOMPARE(curParts.size(), 3);
    const int tmuxCursorY = curParts[0].toInt();
    // Sanity: capture really is over-tall (history present) and the cursor is
    // parked above the bottom row (blank rows below it) — the shape that triggers
    // the bug. Without both, the recovered frame can't be misaligned.
    QVERIFY2(curParts[2].toInt() > 0,
             qPrintable(QStringLiteral("test setup: expected scrollback history, got history_size=%1").arg(curParts[2])));
    QVERIFY2(tmuxCursorY < curParts[1].toInt() - 1,
             qPrintable(QStringLiteral("test setup: expected cursor above the bottom row, cursor_y=%1 pane_height=%2")
                            .arg(tmuxCursorY).arg(curParts[1])));

    // Attach kmux → pane state recovery replays the frame and restores cursor.
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    Session *paneSession = sessions.first();
    QVERIFY(paneSession);

    // Wait for the recovered frame (the input-line marker) to be injected.
    QTRY_VERIFY_WITH_TIMEOUT(
        paneSession->getAllDisplayedText(false).contains(QStringLiteral("BOXINPUTMARKER")), 10000);
    QTest::qWait(500);

    Screen *screen = paneSession->emulation()->createWindow()->screen();
    const int kmuxCursorY = screen->getCursorY();

    // The recovered screen must place the input-line marker on the SAME row as
    // the cursor. If it doesn't, text typed at the cursor renders on the wrong
    // row — the user-visible bug ("qwrt" landing on the box border instead of
    // the input line).
    //
    // Screen selection coordinates count from the top of the scrollback, so the
    // visible region starts at getHistLines() — reading from line 0 would return
    // scrollback, not the visible screen.
    const int histLines = screen->getHistLines();
    auto visibleRowText = [&](int row) {
        screen->setSelectionStart(0, histLines + row, false);
        screen->setSelectionEnd(screen->getColumns() - 1, histLines + row, false);
        return screen->selectedText(Screen::PlainText);
    };
    int markerRow = -1;
    for (int row = 0; row < screen->getLines(); ++row) {
        if (visibleRowText(row).contains(QStringLiteral("BOXINPUTMARKER"))) {
            markerRow = row;
            break;
        }
    }
    QVERIFY2(markerRow >= 0, "input-line marker not found on the recovered screen");

    QVERIFY2(markerRow == kmuxCursorY,
             qPrintable(QStringLiteral("recovered input line is on row %1 but the cursor is on row %2 "
                                       "(off by %3): typed input would render on the wrong row. "
                                       "tmux cursor_y=%4, pane_height=%5, history_size=%6.")
                            .arg(markerRow)
                            .arg(kmuxCursorY)
                            .arg(markerRow - kmuxCursorY)
                            .arg(tmuxCursorY)
                            .arg(curParts[1])
                            .arg(curParts[2])));

    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSplitterResizePropagatedToTmux()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Query initial pane sizes
    QProcess tmuxListPanes;
    tmuxListPanes.start(tmuxPath,
                        {QStringLiteral("-S"),
                         ctx.socketPath,
                         QStringLiteral("list-panes"),
                         QStringLiteral("-t"),
                         ctx.sessionName,
                         QStringLiteral("-F"),
                         QStringLiteral("#{pane_width}")});
    QVERIFY(tmuxListPanes.waitForFinished(5000));
    QCOMPARE(tmuxListPanes.exitCode(), 0);
    QStringList initialWidths = QString::fromUtf8(tmuxListPanes.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'));
    QCOMPARE(initialWidths.size(), 2);
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Apply the initial layout to set Konsole widget sizes to match the layout
    auto initialLayout = TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))});
    TmuxTestFixture::applyKonsoleLayout(initialLayout, attach.mw->viewManager());

    // Find the split pane splitter
    ViewSplitter *paneSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 2) {
                paneSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");
    QCOMPARE(paneSplitter->orientation(), Qt::Horizontal);

    auto *leftDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(0));
    auto *rightDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(1));
    QVERIFY(leftDisplay);
    QVERIFY(rightDisplay);

    // Read current splitter sizes and display dimensions
    QList<int> sizes = paneSplitter->sizes();
    QCOMPARE(sizes.size(), 2);
    // Move the splitter: make left pane significantly larger (3/4 vs 1/4).
    int total = sizes[0] + sizes[1];
    int newLeft = total * 3 / 4;
    int newRight = total - newLeft;
    paneSplitter->setSizes({newLeft, newRight});

    // Force display widgets to the new pixel sizes and send resize events
    int displayHeight = leftDisplay->height();
    leftDisplay->resize(newLeft, displayHeight);
    rightDisplay->resize(newRight, displayHeight);
    QResizeEvent leftResizeEvent(QSize(newLeft, displayHeight), leftDisplay->size());
    QResizeEvent rightResizeEvent(QSize(newRight, displayHeight), rightDisplay->size());
    QCoreApplication::sendEvent(leftDisplay, &leftResizeEvent);
    QCoreApplication::sendEvent(rightDisplay, &rightResizeEvent);
    QCoreApplication::processEvents();

    // Verify the resize actually produced different column counts
    QVERIFY2(leftDisplay->columns() != rightDisplay->columns(),
             qPrintable(QStringLiteral("Expected different column counts but both are %1").arg(leftDisplay->columns())));

    // Trigger splitterMoved signal (setSizes doesn't emit it automatically)
    Q_EMIT paneSplitter->splitterMoved(newLeft, 1);

    // Verify the 3:1 splitter move propagated to tmux. Compare ratios, not
    // absolute cells: TerminalDisplay::columns() excludes inner margin while
    // tmux's pane_width derives from the page-wide window size (see
    // TmuxResizeCoordinator::sendClientSize), so they differ by ~1 cell per
    // pane by design.
    QString lastTmuxOutput;
    int lastW0 = -1, lastH0 = -1, lastW1 = -1, lastH1 = -1;
    double lastRatio = -1.0;
    QTRY_VERIFY2_WITH_TIMEOUT(
        [&]() {
            QProcess check;
            check.start(tmuxPath,
                        {QStringLiteral("-S"),
                         ctx.socketPath,
                         QStringLiteral("list-panes"),
                         QStringLiteral("-t"),
                         ctx.sessionName,
                         QStringLiteral("-F"),
                         QStringLiteral("#{pane_width} #{pane_height}")});
            check.waitForFinished(3000);
            lastTmuxOutput = QString::fromUtf8(check.readAllStandardOutput()).trimmed();
            QStringList paneLines = lastTmuxOutput.split(QLatin1Char('\n'));
            if (paneLines.size() != 2)
                return false;
            QStringList pane0 = paneLines[0].split(QLatin1Char(' '));
            QStringList pane1 = paneLines[1].split(QLatin1Char(' '));
            if (pane0.size() != 2 || pane1.size() != 2)
                return false;
            lastW0 = pane0[0].toInt();
            lastH0 = pane0[1].toInt();
            lastW1 = pane1[0].toInt();
            lastH1 = pane1[1].toInt();
            if (lastW0 <= lastW1)
                return false; // left must be wider after 3:1 resize
            // Ratio within 10% of 3:1, both panes same height (sibling in HSplit).
            lastRatio = double(lastW0) / double(lastW1);
            return lastRatio > 2.7 && lastRatio < 3.3 && lastH0 == lastH1;
        }(),
        qPrintable(QStringLiteral("tmux list-panes: [%1] | parsed w0=%2 h0=%3 w1=%4 h1=%5 ratio=%6 | leftDisplay->columns()=%7 rightDisplay->columns()=%8 "
                                  "newLeft=%9 newRight=%10 total=%11")
                       .arg(lastTmuxOutput)
                       .arg(lastW0)
                       .arg(lastH0)
                       .arg(lastW1)
                       .arg(lastH1)
                       .arg(lastRatio)
                       .arg(leftDisplay->columns())
                       .arg(rightDisplay->columns())
                       .arg(newLeft)
                       .arg(newRight)
                       .arg(total)),
        10000);

    // Also verify tmux window size matches
    // Verify tmux window size is internally consistent: for an HSplit with
    // two panes, window_width = pane_left_width + 1 (separator) + pane_right_width.
    {
        QProcess checkPanes;
        checkPanes.start(tmuxPath,
                         {QStringLiteral("-S"),
                          ctx.socketPath,
                          QStringLiteral("list-panes"),
                          QStringLiteral("-t"),
                          ctx.sessionName,
                          QStringLiteral("-F"),
                          QStringLiteral("#{pane_width} #{pane_height}")});
        QVERIFY(checkPanes.waitForFinished(3000));
        QStringList paneLines = QString::fromUtf8(checkPanes.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'));
        QCOMPARE(paneLines.size(), 2);
        QStringList p0 = paneLines[0].split(QLatin1Char(' '));
        QStringList p1 = paneLines[1].split(QLatin1Char(' '));
        int paneSumWidth = p0[0].toInt() + 1 + p1[0].toInt();
        int paneHeight = p0[1].toInt();

        QProcess checkWindow;
        checkWindow.start(tmuxPath,
                          {QStringLiteral("-S"),
                           ctx.socketPath,
                           QStringLiteral("list-windows"),
                           QStringLiteral("-t"),
                           ctx.sessionName,
                           QStringLiteral("-F"),
                           QStringLiteral("#{window_width} #{window_height}")});
        QVERIFY(checkWindow.waitForFinished(3000));
        QStringList windowSize = QString::fromUtf8(checkWindow.readAllStandardOutput()).trimmed().split(QLatin1Char(' '));
        QCOMPARE(windowSize.size(), 2);
        int windowWidth = windowSize[0].toInt();
        int windowHeight = windowSize[1].toInt();
        QCOMPARE(windowWidth, paneSumWidth);
        QCOMPARE(windowHeight, paneHeight);
    }

    // Wait for any pending layout-change callbacks to finish
    QTest::qWait(500);

    // Kill the tmux session first to avoid layout-change during teardown
    // (cleanup guard handles this, but we want it early)
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxPaneTitleInfo()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // cd to /tmp so we have a known directory
    QProcess sendCd;
    sendCd.start(tmuxPath,
                 {QStringLiteral("-S"),
                  ctx.socketPath,
                  QStringLiteral("send-keys"),
                  QStringLiteral("-t"),
                  ctx.sessionName,
                  QStringLiteral("cd /tmp"),
                  QStringLiteral("Enter")});
    QVERIFY(sendCd.waitForFinished(5000));
    QCOMPARE(sendCd.exitCode(), 0);
    QTest::qWait(500);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the pane session (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    auto *virtualSession = qobject_cast<VirtualSession *>(paneSession);
    QVERIFY(virtualSession);

    // Wait for pane title info to be queried
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QString title = paneSession->getDynamicTitle();
        return title.contains(QStringLiteral("tmp")) || title.contains(QStringLiteral("bash"));
    }(), 10000);

    // Verify that the tab title for the tmux window is set from #{window_name}
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    int paneId = controller->paneIdForSession(paneSession);
    int windowId = controller->windowIdForPane(paneId);
    QVERIFY(windowId >= 0);
    int tabIndex = controller->windowToTabIndex().value(windowId, -1);
    QVERIFY(tabIndex >= 0);
    QString tabText = attach.container->tabText(tabIndex);
    QVERIFY2(!tabText.isEmpty(), "Tab text should not be empty for tmux window");

    // Cleanup
    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testManyPaneMetadataAndResize_data()
{
    QTest::addColumn<int>("windowCount");
    QTest::addColumn<int>("panesPerWindow");
    QTest::newRow("one-pane") << 1 << 1;
    QTest::newRow("eight-tabs") << 8 << 1;
    QTest::newRow("32-tabs") << 32 << 1;
    QTest::newRow("64-tabs") << 64 << 1;
    QTest::newRow("eight-splits") << 1 << 8;
    QTest::newRow("32-splits") << 1 << 32;
    QTest::newRow("64-splits") << 1 << 64;
}

void TmuxIntegrationTest::testManyPaneMetadataAndResize()
{
    QFETCH(int, windowCount);
    QFETCH(int, panesPerWindow);
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 300"), tmuxPath, m_tmuxTmpDir.path(), ctx, 1023, 100);
    auto cleanup = qScopeGuard([&] {
        QProcess::execute(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
    });
    auto runTmux = [&](const QStringList &arguments, QString *output = nullptr) {
        QProcess process;
        process.start(tmuxPath, QStringList{QStringLiteral("-S"), ctx.socketPath} + arguments);
        if (!process.waitForFinished(5000) || process.exitCode() != 0) {
            qWarning() << arguments << process.readAllStandardError();
            return false;
        }
        if (output) {
            *output = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
        }
        return true;
    };

    // An unrelated session must not affect the workspace or the pane titles.
    QVERIFY(runTmux({QStringLiteral("new-session"), QStringLiteral("-d"), QStringLiteral("-s"), QStringLiteral("unrelated"), QStringLiteral("sleep 300")}));
    QVERIFY(runTmux({QStringLiteral("set-option"), QStringLiteral("-g"), QStringLiteral("automatic-rename"), QStringLiteral("off")}));
    QVERIFY(runTmux({QStringLiteral("set-option"), QStringLiteral("-g"), QStringLiteral("pane-base-index"), QStringLiteral("3")}));
    const QString directory = m_tmuxTmpDir.path() + QStringLiteral("/metadata's directory\nsecond line");
    QVERIFY(QDir().mkpath(directory));
    QStringList windowTokens;
    QStringList paneTokens;
    for (int w = 0; w < windowCount; ++w) {
        QString window;
        if (w == 0) {
            QVERIFY(runTmux({QStringLiteral("list-windows"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-F"), QStringLiteral("#{window_id}")},
                            &window));
            QVERIFY(runTmux({QStringLiteral("respawn-pane"),
                             QStringLiteral("-k"),
                             QStringLiteral("-t"),
                             window,
                             QStringLiteral("-c"),
                             directory,
                             QStringLiteral("sleep 300")}));
        } else {
            QVERIFY(runTmux({QStringLiteral("new-window"),
                             QStringLiteral("-d"),
                             QStringLiteral("-t"),
                             ctx.sessionName,
                             QStringLiteral("-c"),
                             directory,
                             QStringLiteral("-P"),
                             QStringLiteral("-F"),
                             QStringLiteral("#{window_id}"),
                             QStringLiteral("sleep 300")},
                            &window));
        }
        windowTokens.append(window);
        QVERIFY(runTmux({QStringLiteral("rename-window"), QStringLiteral("-t"), window, QStringLiteral("scale window %1").arg(w)}));
        for (int p = 1; p < panesPerWindow; ++p) {
            QVERIFY(runTmux({QStringLiteral("split-window"),
                             QStringLiteral("-d"),
                             QStringLiteral("-h"),
                             QStringLiteral("-t"),
                             window + QStringLiteral(".3"),
                             QStringLiteral("-l"),
                             QStringLiteral("2"),
                             QStringLiteral("-c"),
                             directory,
                             QStringLiteral("sleep 300")}));
        }
        QVERIFY(runTmux({QStringLiteral("select-layout"), QStringLiteral("-t"), window, QStringLiteral("tiled")}));
        QString panes;
        QVERIFY(runTmux({QStringLiteral("list-panes"), QStringLiteral("-t"), window, QStringLiteral("-F"), QStringLiteral("#{pane_id}")}, &panes));
        const QStringList ids = panes.split(QLatin1Char('\n'));
        QCOMPARE(ids.size(), panesPerWindow);
        paneTokens.append(ids);
        for (const QString &id : ids) {
            QVERIFY(runTmux({QStringLiteral("select-pane"), QStringLiteral("-t"), id, QStringLiteral("-T"), QStringLiteral("scale title ") + id}));
        }
        // Exercise snapshots whose active pane is not their first pane.
        QVERIFY(runTmux({QStringLiteral("select-pane"), QStringLiteral("-t"), ids.last()}));
    }
    QVERIFY(runTmux({QStringLiteral("select-window"), QStringLiteral("-t"), windowTokens.first()}));

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    QVERIFY(attach.mw);
    auto *controller = attach.bridge->controller();
    QVERIFY(controller);
    QTRY_COMPARE_WITH_TIMEOUT(attach.container->count(), windowCount, 15000);
    attach.mw->resize(1600, 1000);
    attach.mw->show();

    auto metadataMatches = [&] {
        const auto snapshot = controller->workspaceSnapshot();
        if (!snapshot.isValid() || snapshot.sessionName != ctx.sessionName || snapshot.windows.size() != windowCount) {
            return false;
        }
        for (int w = 0; w < windowCount; ++w) {
            const auto &window = snapshot.windows[w];
            if (window.windowId != windowTokens[w].mid(1).toInt() || window.name != QStringLiteral("scale window %1").arg(w)
                || window.panes.size() != panesPerWindow || !TmuxLayoutParser::parse(window.layout).has_value()) {
                return false;
            }
            for (const auto &pane : window.panes) {
                Session *session = controller->sessionForPane(pane.paneId);
                if (!session || controller->paneIdForSession(session) != pane.paneId || pane.workingDirectory != directory
                    || session->currentWorkingDirectory() != directory || session->userTitle() != QStringLiteral("scale title %%1").arg(pane.paneId)) {
                    return false;
                }
            }
        }
        return true;
    };
    QTRY_VERIFY_WITH_TIMEOUT(metadataMatches(), 15000);

    // Exercise the same complete layout walk used after resizing or changing
    // focus. Record its cost without making correctness depend on host speed.
    controller->sendClientSize();
    QTest::qWait(200);
    QElapsedTimer timer;
    timer.start();
    constexpr int iterations = 100;
    for (int i = 0; i < iterations; ++i) {
        controller->sendClientSize();
    }
    qInfo() << "resize traversal:" << windowCount << "windows," << panesPerWindow << "panes/window," << timer.nsecsElapsed() / iterations << "ns/call";

    // Metadata must keep updating on hidden tabs, including the complete saved
    // layout after a resize and a title changed by another tmux client.
    const QString changedPane = paneTokens.last();
    const int changedPaneId = changedPane.mid(1).toInt();
    QVERIFY(runTmux({QStringLiteral("select-pane"), QStringLiteral("-t"), changedPane, QStringLiteral("-T"), QStringLiteral("updated background title")}));
    QTRY_COMPARE_WITH_TIMEOUT(controller->sessionForPane(changedPaneId)->userTitle(), QStringLiteral("updated background title"), 10000);
    for (const QString &window : windowTokens) {
        // tmux 3.8 returns JSON layouts to ordinary command clients, while
        // kmux's control client still receives the legacy layout format.
        // Query through that client so both sides describe the same format.
        QString layout;
        bool layoutReceived = false;
        bool layoutQuerySucceeded = false;
        controller->gateway()->sendCommand(TmuxCommand(QStringLiteral("display-message"))
                                               .flag(QStringLiteral("-p"))
                                               .windowTarget(window.mid(1).toInt())
                                               .format(QStringLiteral("#{window_layout}")),
                                           [&](bool success, const QString &response) {
                                               layoutQuerySucceeded = success;
                                               layout = response.trimmed();
                                               layoutReceived = true;
                                           });
        QTRY_VERIFY_WITH_TIMEOUT(layoutReceived, 5000);
        QVERIFY(layoutQuerySucceeded);
        QVERIFY(TmuxLayoutParser::parse(layout).has_value());
        QTRY_VERIFY_WITH_TIMEOUT(
            [&] {
                for (const auto &saved : controller->workspaceSnapshot().windows) {
                    if (saved.windowId == window.mid(1).toInt()) {
                        return saved.layout == layout;
                    }
                }
                return false;
            }(),
            10000);
    }

    // Switching sessions destroys the old views; reverse lookups and metadata
    // must follow the replacement sessions rather than stale pointer entries.
    QString otherSession;
    QVERIFY(
        runTmux({QStringLiteral("display-message"), QStringLiteral("-p"), QStringLiteral("-t"), QStringLiteral("unrelated"), QStringLiteral("#{session_id}")},
                &otherSession));
    controller->requestSwitchSession(otherSession.mid(1).toInt());
    QTRY_COMPARE_WITH_TIMEOUT(controller->sessionName(), QStringLiteral("unrelated"), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(attach.container->count(), 1, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(controller->workspaceSnapshot().sessionName, QStringLiteral("unrelated"), 10000);
    for (const QString &pane : paneTokens) {
        QVERIFY(!controller->hasPane(pane.mid(1).toInt()));
    }
    const auto sessions = attach.mw->viewManager()->sessions();
    QCOMPARE(sessions.size(), 1);
    const int replacementPaneId = controller->paneIdForSession(sessions.first());
    QVERIFY(replacementPaneId >= 0);
    QCOMPARE(controller->sessionForPane(replacementPaneId), sessions.first());
    controller->sendClientSize();

    QString originalSession;
    QVERIFY(runTmux({QStringLiteral("display-message"), QStringLiteral("-p"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("#{session_id}")},
                    &originalSession));
    QVERIFY(runTmux({QStringLiteral("select-pane"), QStringLiteral("-t"), changedPane, QStringLiteral("-T"), QStringLiteral("scale title ") + changedPane}));
    controller->requestSwitchSession(originalSession.mid(1).toInt());
    QTRY_COMPARE_WITH_TIMEOUT(controller->sessionName(), ctx.sessionName, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(metadataMatches(), 15000);
    controller->sendClientSize();
}

void TmuxIntegrationTest::testTabTextPreservesEmojiOverMockRshStrippingLocale()
{
    // Regression for the `kmux --rsh ssh host` UTF-8 sanitization bug:
    // sshd doesn't forward LC_*/LANG by default, so the remote tmux client
    // probes locale, finds POSIX, and runs utf8_sanitize() on every
    // control-mode response — turning ✳ (U+2733) and friends into `_`
    // before kmux ever sees them. Fix: TmuxProcessBridge passes `-u` to
    // tmux, forcing CLIENT_UTF8 regardless of locale.
    //
    // We don't need real SSH for this test: a one-line bash script that
    // drops the host arg and clears locale env vars reproduces the exact
    // condition. Without the `-u` fix this test fails with `_` in tabText.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Mock ssh: $1 is the "host", rest is the command. Strip host, wipe
    // locale, exec the rest. This is what real sshd hands tmux when LC_*
    // isn't in AcceptEnv.
    const QString mockRsh = m_tmuxTmpDir.path() + QStringLiteral("/mock_ssh.sh");
    {
        QFile f(mockRsh);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("#!/bin/bash\n"
                "shift  # drop the \"remote host\" arg\n"
                "# Reproduce what sshd hands to its exec child: no LC_*/LANG,\n"
                "# no TMUX. (tmux short-circuits to CLIENT_UTF8 if TMUX is set,\n"
                "# so leaving it inherited would mask the bug we're testing.)\n"
                "unset LANG LANGUAGE LC_ALL LC_CTYPE LC_COLLATE LC_MESSAGES LC_NUMERIC LC_TIME TMUX TMUX_PANE\n"
                "export LC_ALL=POSIX LC_CTYPE=POSIX\n"
                "exec \"$@\"\n");
        f.close();
    }
    QVERIFY(QFile::setPermissions(mockRsh,
                                  QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    QProcess sendOsc;
    sendOsc.start(tmuxPath,
                  {QStringLiteral("-S"),
                   ctx.socketPath,
                   QStringLiteral("send-keys"),
                   QStringLiteral("-t"),
                   ctx.sessionName,
                   QStringLiteral("printf '\\033]2;\\xe2\\x9c\\xb3 idle-marker\\033\\\\'"),
                   QStringLiteral("Enter")});
    QVERIFY(sendOsc.waitForFinished(5000));
    QCOMPARE(sendOsc.exitCode(), 0);
    QTest::qWait(500);

    // Confirm tmux server stored ✳.
    QProcess readTitle;
    readTitle.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath,
                               QStringLiteral("display-message"),
                               QStringLiteral("-t"), ctx.sessionName,
                               QStringLiteral("-p"), QStringLiteral("#{pane_title}")});
    QVERIFY(readTitle.waitForFinished(5000));
    QVERIFY2(readTitle.readAllStandardOutput().trimmed().contains("\xe2\x9c\xb3"),
             "tmux server didn't store ✳ — OSC delivery failed, test premise broken");

    // Attach kmux through the mock rsh wrapper. This forces TmuxProcessBridge
    // through the rsh code path AND wipes the locale that tmux would otherwise
    // pick up — reproducing the SSH condition without needing SSH.
    QPointer<MainWindow> mw = new MainWindow();
    auto *bridge = new TmuxProcessBridge(mw->viewManager(), mw);
    const bool started = bridge->start(
        tmuxPath,
        {QStringLiteral("-S"), ctx.socketPath},
        {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), ctx.sessionName},
        {mockRsh, QStringLiteral("fake-host")});
    QVERIFY2(started, "TmuxProcessBridge failed to start under mock rsh");

    auto *container = mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_VERIFY_WITH_TIMEOUT(container->count() >= 1, 10000);

    const auto sessions = mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    Session *paneSession = sessions.first();

    paneSession->setTabTitleFormat(Session::LocalTabTitle, QStringLiteral("%w"));

    QTRY_VERIFY_WITH_TIMEOUT(paneSession->userTitle().contains(QChar(0x2733)), 10000);

    qWarning().noquote() << "rsh+POSIX userTitle bytes :"
                         << paneSession->userTitle().toUtf8().toHex(' ');

    auto *sessionCtrl = mw->viewManager()->activeViewController();
    QVERIFY(sessionCtrl);
    QVERIFY(QMetaObject::invokeMethod(sessionCtrl, "snapshot", Qt::DirectConnection));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    int paneId = controller->paneIdForSession(paneSession);
    int windowId = controller->windowIdForPane(paneId);
    int tabIndex = controller->windowToTabIndex().value(windowId, -1);
    QVERIFY(tabIndex >= 0);

    QTRY_VERIFY_WITH_TIMEOUT(
        container->tabText(tabIndex).contains(QStringLiteral("idle-marker")),
        10000);

    const QString tabText = container->tabText(tabIndex);
    qWarning().noquote() << "rsh+POSIX tab text bytes  :"
                         << tabText.toUtf8().toHex(' ')
                         << " text=[" << tabText << "]";

    // The whole point of the fix: even under POSIX locale on the rsh side,
    // ✳ must survive because tmux is invoked with `-u`.
    QVERIFY2(tabText.contains(QChar(0x2733)),
             qPrintable(QStringLiteral("tab text lost ✳ under mock rsh; got: [%1]").arg(tabText)));

    const auto allSessions = mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!mw, 10000);
    delete mw.data();
}

void TmuxIntegrationTest::testCustomTabTitleSurvivesTabSwitch_data()
{
    QTest::addColumn<bool>("splitPane");
    QTest::addColumn<bool>("delayedRsh");
    QTest::addColumn<QString>("backgroundChange");
    QTest::newRow("single-pane") << false << false << QString();
    QTest::newRow("split-pane") << true << false << QString();
    QTest::newRow("single-pane-rsh") << false << true << QString();
    QTest::newRow("split-pane-rsh") << true << true << QString();
    QTest::newRow("application-title") << false << false << QStringLiteral("title");
    QTest::newRow("background-layout") << true << false << QStringLiteral("layout");
    QTest::newRow("application-title-rsh") << false << true << QStringLiteral("title");
    QTest::newRow("background-layout-rsh") << true << true << QStringLiteral("layout");
}

void TmuxIntegrationTest::testCustomTabTitleSurvivesTabSwitch()
{
    QFETCH(bool, splitPane);
    QFETCH(bool, delayedRsh);
    QFETCH(QString, backgroundChange);
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    TmuxTestFixture::SessionContext ctx;
    const auto pane = TmuxTestFixture::pane(QStringLiteral("bash --norc --noprofile"), 50, 20, true);
    TmuxTestFixture::setupTmuxSession(splitPane ? TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 120"), 50, 20), pane}) : pane,
                                      tmuxPath,
                                      m_tmuxTmpDir.path(),
                                      ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    QProcess otherWindow;
    otherWindow.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-d"), QStringLiteral("sleep 120")});
    QVERIFY(otherWindow.waitForFinished(5000));
    QCOMPARE(otherWindow.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    if (delayedRsh) {
        const QString relay = QFINDTESTDATA("../../scripts/autotests/fixtures/delayed-output.py");
        QVERIFY(!relay.isEmpty());
        const QString wrapperPath = m_tmuxTmpDir.path() + QStringLiteral("/title-rsh.sh");
        QFile wrapper(wrapperPath);
        QVERIFY(wrapper.open(QIODevice::WriteOnly));
        wrapper.write(QStringLiteral("#!/bin/sh\nexec python3 '%1' 0.15 \"$@\"\n").arg(relay).toUtf8());
        wrapper.close();
        QVERIFY(QFile::setPermissions(wrapperPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        attach.mw = new MainWindow();
        attach.bridge = new TmuxProcessBridge(attach.mw->viewManager(), attach.mw);
        QVERIFY(attach.bridge->start(tmuxPath,
                                     {QStringLiteral("-S"), ctx.socketPath},
                                     {QStringLiteral("attach-session"), QStringLiteral("-t"), ctx.sessionName},
                                     {wrapperPath}));
        QTRY_VERIFY_WITH_TIMEOUT(!attach.mw->viewManager()->sessions().isEmpty(), 10000);
    } else {
        TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    }
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));
    auto *container = attach.mw->viewManager()->activeContainer();
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 5000);
    const int paneId = splitPane ? 1 : 0;
    QTRY_COMPARE_WITH_TIMEOUT(controller->activePaneId(), paneId, 5000);
    Session *session = controller->sessionForPane(paneId);
    QVERIFY(session && !session->views().isEmpty());
    auto *display = session->views().first();
    QTRY_VERIFY_WITH_TIMEOUT(display->hasFocus(), 5000);
    const int tabIndex = container->currentIndex();
    const int otherIndex = 1 - tabIndex;

    if (backgroundChange == QStringLiteral("title")) {
        // Application titles still work until the user explicitly renames.
        QProcess title;
        title.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("send-keys"),
                     QStringLiteral("-t"),
                     QLatin1Char('%') + QString::number(paneId),
                     QStringLiteral("printf '\\033]30;initial-app-name\\007'"),
                     QStringLiteral("Enter")});
        QVERIFY(title.waitForFinished(5000));
        QCOMPARE(title.exitCode(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(container->tabText(tabIndex), QStringLiteral("initial-app-name"), 5000);
    }

    // Use the same dialog and acceptance path as a user renaming the tab.
    // KColorCombo reads clipboard MIME data during construction; offscreen
    // tests start without any, unlike a desktop clipboard provider.
    if (!QApplication::clipboard()->mimeData()) {
        QApplication::clipboard()->setText(QString());
    }
    QTest::mouseDClick(container->tabBar(), Qt::LeftButton, Qt::NoModifier, container->tabBar()->tabRect(tabIndex).center());
    RenameTabDialog *dialog = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((dialog = attach.mw->findChild<RenameTabDialog *>()) != nullptr, 5000);
    const QString customTitle = QStringLiteral("My custom work tab");
    auto *edit = dialog->findChild<QLineEdit *>(QStringLiteral("tabTitleEdit"));
    QVERIFY(edit);
    edit->selectAll();
    QTest::keyClicks(edit, customTitle);
    QTest::mouseClick(dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok), Qt::LeftButton);
    QTRY_VERIFY_WITH_TIMEOUT(session->isTabTitleSetByUser(), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(container->tabText(tabIndex), customTitle, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw->findChild<RenameTabDialog *>(), 5000);
    // The offscreen platform has no window manager to reactivate the parent
    // after closing a modal dialog.
    attach.mw->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    if (!backgroundChange.isEmpty()) {
        QTest::mouseClick(container->tabBar(), Qt::LeftButton, Qt::NoModifier, container->tabBar()->tabRect(otherIndex).center());
        QTRY_COMPARE_WITH_TIMEOUT(container->currentIndex(), otherIndex, 5000);
        QTest::qWait(500);
        QPointer<ViewSplitter> previousSplitter = container->viewSplitterAt(tabIndex);
        QSignalSpy tabChanges(container, &QTabWidget::currentChanged);
        QProcess change;
        if (backgroundChange == QStringLiteral("title")) {
            change.start(tmuxPath,
                         {QStringLiteral("-S"),
                          ctx.socketPath,
                          QStringLiteral("send-keys"),
                          QStringLiteral("-t"),
                          QLatin1Char('%') + QString::number(paneId),
                          QStringLiteral("printf '\\033]30;application-name\\007\\033]2;application-window\\007'"),
                          QStringLiteral("Enter")});
        } else {
            change.start(tmuxPath,
                         {QStringLiteral("-S"),
                          ctx.socketPath,
                          QStringLiteral("select-layout"),
                          QStringLiteral("-t"),
                          QStringLiteral("@0"),
                          QStringLiteral("even-vertical")});
        }
        QVERIFY(change.waitForFinished(5000));
        QCOMPARE(change.exitCode(), 0);
        if (backgroundChange == QStringLiteral("title")) {
            QTRY_COMPARE_WITH_TIMEOUT(session->userTitle(), QStringLiteral("application-window"), 5000);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(previousSplitter.isNull(), 5000);
        }
        QCOMPARE(container->currentIndex(), otherIndex);
        QVERIFY(container->viewSplitterAt(otherIndex)->activeTerminalDisplay()->hasFocus());
        // Inserting/removing the rebuilt page may shift the active index,
        // but must never bring the background window (index zero) forward.
        for (const auto &change : tabChanges) {
            QVERIFY(change.first().toInt() != tabIndex);
        }
        QTest::mouseClick(container->tabBar(), Qt::LeftButton, Qt::NoModifier, container->tabBar()->tabRect(tabIndex).center());
        QTRY_VERIFY_WITH_TIMEOUT(display->hasFocus(), 5000);
        QCOMPARE(session->tabTitleFormat(Session::LocalTabTitle), customTitle);
        QCOMPARE(container->tabText(tabIndex), customTitle);
    }

    for (int i = 0; i < 5; ++i) {
        QTest::mouseClick(container->tabBar(), Qt::LeftButton, Qt::NoModifier, container->tabBar()->tabRect(otherIndex).center());
        QTRY_COMPARE_WITH_TIMEOUT(container->currentIndex(), otherIndex, 5000);
        QTest::qWait(200);
        QTest::mouseClick(container->tabBar(), Qt::LeftButton, Qt::NoModifier, container->tabBar()->tabRect(tabIndex).center());
        QTRY_VERIFY_WITH_TIMEOUT(display->hasFocus(), 5000);
        QCOMPARE(session->tabTitleFormat(Session::LocalTabTitle), customTitle);
        QTRY_COMPARE_WITH_TIMEOUT(container->tabText(tabIndex), customTitle, 5000);
    }
    for (int i = 0; i < 20; ++i) {
        QTest::mouseClick(container->tabBar(), Qt::LeftButton, Qt::NoModifier, container->tabBar()->tabRect(otherIndex).center());
        QTest::mouseClick(container->tabBar(), Qt::LeftButton, Qt::NoModifier, container->tabBar()->tabRect(tabIndex).center());
    }
    QTest::qWait(1500);
    QCOMPARE(container->currentIndex(), tabIndex);
    QCOMPARE(session->tabTitleFormat(Session::LocalTabTitle), customTitle);
    QCOMPARE(container->tabText(tabIndex), customTitle);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testMainWindowTitleReflectsTmuxPane()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Make the pane's cwd a known token so we can assert %d expansion.
    QProcess sendCd;
    sendCd.start(tmuxPath,
                 {QStringLiteral("-S"),
                  ctx.socketPath,
                  QStringLiteral("send-keys"),
                  QStringLiteral("-t"),
                  ctx.sessionName,
                  QStringLiteral("cd /tmp"),
                  QStringLiteral("Enter")});
    QVERIFY(sendCd.waitForFinished(5000));
    QCOMPARE(sendCd.exitCode(), 0);
    QTest::qWait(500);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw, 5000));

    // Wait for the post-attach pane-info poll to fold pane_current_command
    // (%n) and pane_current_path (%d) into the VirtualSession.
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            const QString title = attach.mw->windowTitle();
            return title.contains(QStringLiteral("tmp")) && title.contains(QStringLiteral("bash"));
        }(),
        10000);

    const QString finalTitle = attach.mw->windowTitle();
    qWarning() << "MainWindow title:" << finalTitle;

    QVERIFY2(!finalTitle.isEmpty(), "MainWindow title is empty when attached to tmux — useless");
    // The empty-SSH-format failure mode the user reported was a literal
    // "() — kmux" caption, produced when getDynamicTitle() picked the
    // RemoteTabTitleFormat "(%u) %H" but couldn't extract user/host.
    QVERIFY2(!finalTitle.startsWith(QStringLiteral("()")),
             qPrintable(QStringLiteral("MainWindow title \"%1\" starts with empty-format placeholder \"()\"").arg(finalTitle)));
    // After Phase 1, the existing %d / %n placeholders pull from
    // pane_current_path / pane_current_command via setExternalCurrentDir
    // and setExternalProcessName, so the default LocalTabTitleFormat
    // "%d : %n" should produce something readable.
    QVERIFY2(finalTitle.contains(QStringLiteral("tmp")),
             qPrintable(QStringLiteral("MainWindow title \"%1\" does not contain cwd basename \"tmp\" — %d expansion broken").arg(finalTitle)));
    QVERIFY2(finalTitle.contains(QStringLiteral("bash")),
             qPrintable(QStringLiteral("MainWindow title \"%1\" does not contain pane command \"bash\" — %n expansion broken").arg(finalTitle)));

    // Cleanup
    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSshInsideTmuxResolvesUserAndHost()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Replace the bash process in the pane with sh, but argv[0] = "ssh" via
    // bash's `exec -a`. tmux's pane_current_command on Linux comes from
    // /proc/<pid>/cmdline argv[0], so the pane reports its command as "ssh"
    // — which triggers Konsole's SSH expansion path. SSHProcessInfo then
    // parses the rest of /proc/<pid>/cmdline to extract user and host.
    //
    // 198.51.100.42 is in the TEST-NET-2 range and unallocated, so a
    // string match on it can't false-match anything else on the system.
    const QString fakeUser = QStringLiteral("kmuxtest");
    const QString fakeHost = QStringLiteral("198.51.100.42");
    const QString sshArgs = fakeUser + QLatin1Char('@') + fakeHost;
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("exec -a ssh sh -c 'while :; do sleep 1; done' ") + sshArgs,
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);
    QTest::qWait(500);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw, 5000));

    // The pre-fix failure mode was that pane_pid wasn't pushed into the
    // VirtualSession's ProcessInfo, so SSHProcessInfo couldn't read
    // /proc/<pid>/cmdline, so user and host stayed empty, and the
    // RemoteTabTitleFormat "(%u) %H" rendered as just "() ".
    // After Phase 1 the pid is wired through, /proc reads succeed, and
    // both user and host land in the title.
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            const QString title = attach.mw->windowTitle();
            return title.contains(fakeHost);
        }(),
        10000);

    const QString finalTitle = attach.mw->windowTitle();
    qWarning() << "MainWindow title (SSH-in-tmux):" << finalTitle;

    QVERIFY2(finalTitle.contains(fakeHost),
             qPrintable(QStringLiteral("MainWindow title \"%1\" does not contain SSH host \"%2\" — SSHProcessInfo couldn't read /proc/<pid>/cmdline")
                            .arg(finalTitle, fakeHost)));
    QVERIFY2(finalTitle.contains(fakeUser), qPrintable(QStringLiteral("MainWindow title \"%1\" does not contain SSH user \"%2\"").arg(finalTitle, fakeUser)));

    const auto allSessions = attach.mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testWindowNameWithSpaces()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Rename the window to something adversarial: spaces, hex-like tokens, commas, braces
    QString evilName = QStringLiteral("htop lol abc0,80x24,0,0 {evil} [nasty]");
    QProcess renameProc;
    renameProc.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("rename-window"), QStringLiteral("-t"), ctx.sessionName, evilName});
    QVERIFY(renameProc.waitForFinished(5000));
    QCOMPARE(renameProc.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the pane session (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY2(!sessions.isEmpty(), "Expected a tmux pane session to be created despite spaces in window name");
    paneSession = sessions.first();

    // Tab text is now driven by the Konsole title format pipeline (which
    // doesn't include the tmux window name). What we still need to verify
    // is that an adversarial window name does not crash the parse path or
    // leave us without a working tab — i.e. the tab exists and has
    // non-empty, format-expanded text from the underlying pane.
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    int paneId = controller->paneIdForSession(paneSession);
    int windowId = controller->windowIdForPane(paneId);
    QVERIFY(windowId >= 0);
    int tabIndex = controller->windowToTabIndex().value(windowId, -1);
    QVERIFY(tabIndex >= 0);

    // Wait for the post-attach poll to populate cmd/path/pid into the
    // VirtualSession, then for the format pipeline to push a label out.
    QTRY_VERIFY_WITH_TIMEOUT(!attach.container->tabText(tabIndex).isEmpty(), 5000);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSplitPaneFocusesNewPane()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the pane session and its controller (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    int paneId = controller->paneIdForSession(paneSession);
    QVERIFY(paneId >= 0);

    // Record the original pane's display
    auto originalDisplays = paneSession->views();
    QVERIFY(!originalDisplays.isEmpty());
    auto *originalDisplay = originalDisplays.first();

    // Show and activate the window so setFocus() works
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    // Request a horizontal split from within Konsole
    controller->requestSplitPane(paneId, Qt::Horizontal);

    // Wait for the split to appear: a ViewSplitter with 2 TerminalDisplay children
    ViewSplitter *paneSplitter = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        paneSplitter = nullptr;
        auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
        if (!container)
            return false;
        for (int i = 0; i < container->count(); ++i) {
            auto *splitter = container->viewSplitterAt(i);
            if (splitter) {
                auto terminals = splitter->findChildren<TerminalDisplay *>();
                if (terminals.size() == 2) {
                    paneSplitter = splitter;
                    return true;
                }
            }
        }
        return false;
    }(), 10000);
    QVERIFY(paneSplitter);

    // Find the new pane's display (the one that isn't the original)
    auto terminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(terminals.size(), 2);
    TerminalDisplay *newDisplay = nullptr;
    for (auto *td : terminals) {
        if (td != originalDisplay) {
            newDisplay = td;
            break;
        }
    }
    QVERIFY2(newDisplay, "Expected to find a new TerminalDisplay after split");

    // The new pane should have focus
    QTRY_VERIFY_WITH_TIMEOUT(newDisplay->hasFocus(), 5000);

    // Kill the tmux session first to avoid layout-change during teardown
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSplitPaneFocusesNewPaneComplexLayout()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // Create 3 horizontal panes, select pane 0, then split it vertically from Konsole
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")),
                                                                   TmuxTestFixture::pane(QStringLiteral("sleep 60")),
                                                                   TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
                                      tmuxPath,
                                      m_tmuxTmpDir.path(),
                                      ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Select the first pane so we know which one is active before attaching
    QProcess tmuxSelect;
    tmuxSelect.start(tmuxPath,
                     {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("select-pane"), QStringLiteral("-t"), ctx.sessionName + QStringLiteral(":0.0")});
    QVERIFY(tmuxSelect.waitForFinished(5000));
    QCOMPARE(tmuxSelect.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for all 3 panes to appear
    ViewSplitter *paneSplitter = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        paneSplitter = nullptr;
        auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
        if (!container)
            return false;
        for (int i = 0; i < container->count(); ++i) {
            auto *splitter = container->viewSplitterAt(i);
            if (splitter) {
                auto terminals = splitter->findChildren<TerminalDisplay *>();
                if (terminals.size() == 3) {
                    paneSplitter = splitter;
                    return true;
                }
            }
        }
        return false;
    }(), 10000);
    QVERIFY(paneSplitter);

    // Find the pane sessions (all sessions are pane sessions)
    QList<Session *> paneSessions = attach.mw->viewManager()->sessions();
    QVERIFY(paneSessions.size() >= 3);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSessions.first());
    QVERIFY(controller);

    int firstPaneId = controller->paneIdForSession(paneSessions.first());
    QVERIFY(firstPaneId >= 0);

    // Record all existing displays before the split
    auto existingTerminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(existingTerminals.size(), 3);

    // Enlarge the window so the 3-way horizontal layout leaves each pane
    // tall enough for tmux to accept a vertical split.
    attach.mw->resize(2048, 768);
    // Show and activate the window so setFocus() works
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    // Request a vertical split on the first pane
    controller->requestSplitPane(firstPaneId, Qt::Vertical);

    // Wait for 4 panes to appear
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        paneSplitter = nullptr;
        auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
        if (!container)
            return false;
        for (int i = 0; i < container->count(); ++i) {
            auto *splitter = container->viewSplitterAt(i);
            if (splitter) {
                auto terminals = splitter->findChildren<TerminalDisplay *>();
                if (terminals.size() == 4) {
                    paneSplitter = splitter;
                    return true;
                }
            }
        }
        return false;
    }(), 10000);
    QVERIFY(paneSplitter);

    // Find the new display (the one not in existingTerminals)
    auto allTerminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(allTerminals.size(), 4);
    TerminalDisplay *newDisplay = nullptr;
    for (auto *td : allTerminals) {
        if (!existingTerminals.contains(td)) {
            newDisplay = td;
            break;
        }
    }
    QVERIFY2(newDisplay, "Expected to find a new TerminalDisplay after split");

    // The new pane should have focus
    QTRY_VERIFY_WITH_TIMEOUT(newDisplay->hasFocus(), 5000);

    // Kill the tmux session first to avoid layout-change during teardown
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSplitPaneFocusesNewPaneNestedLayout()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // Create nested layout: [ pane0 | [ pane1 / pane2 ] ]
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60"), 14, 7),
                                                                   TmuxTestFixture::vertical({TmuxTestFixture::pane(QStringLiteral("sleep 60")),
                                                                                              TmuxTestFixture::pane(QStringLiteral("sleep 60"))})}),
                                      tmuxPath,
                                      m_tmuxTmpDir.path(),
                                      ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Select the first pane (pane0) so that's what we'll split from Konsole
    QProcess tmuxSelect;
    tmuxSelect.start(tmuxPath,
                     {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("select-pane"), QStringLiteral("-t"), ctx.sessionName + QStringLiteral(":0.0")});
    QVERIFY(tmuxSelect.waitForFinished(5000));
    QCOMPARE(tmuxSelect.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for all 3 panes to appear
    ViewSplitter *paneSplitter = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        paneSplitter = nullptr;
        auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
        if (!container)
            return false;
        for (int i = 0; i < container->count(); ++i) {
            auto *splitter = container->viewSplitterAt(i);
            if (splitter) {
                auto terminals = splitter->findChildren<TerminalDisplay *>();
                if (terminals.size() == 3) {
                    paneSplitter = splitter;
                    return true;
                }
            }
        }
        return false;
    }(), 10000);
    QVERIFY(paneSplitter);

    // Find pane0's session (all sessions are pane sessions)
    QVERIFY(!attach.mw->viewManager()->sessions().isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    // Find pane0: query tmux for pane IDs to find the first one
    QProcess tmuxListPanes;
    tmuxListPanes.start(tmuxPath,
                        {QStringLiteral("-S"),
                         ctx.socketPath,
                         QStringLiteral("list-panes"),
                         QStringLiteral("-t"),
                         ctx.sessionName,
                         QStringLiteral("-F"),
                         QStringLiteral("#{pane_id}")});
    QVERIFY(tmuxListPanes.waitForFinished(5000));
    QCOMPARE(tmuxListPanes.exitCode(), 0);
    QStringList paneIdStrs = QString::fromUtf8(tmuxListPanes.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'));
    QVERIFY(paneIdStrs.size() >= 3);
    // Pane IDs look like %42 — strip the % prefix
    int firstPaneId = paneIdStrs[0].mid(1).toInt();

    // Record all existing displays
    auto existingTerminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(existingTerminals.size(), 3);

    // Enlarge the window so the nested layout leaves pane0 tall enough
    // for tmux to accept a vertical split.
    attach.mw->resize(2048, 768);
    // Show and activate the window
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    // Split pane0 vertically from Konsole
    controller->requestSplitPane(firstPaneId, Qt::Vertical);

    // Wait for 4 panes to appear
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        paneSplitter = nullptr;
        auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
        if (!container)
            return false;
        for (int i = 0; i < container->count(); ++i) {
            auto *splitter = container->viewSplitterAt(i);
            if (splitter) {
                auto terminals = splitter->findChildren<TerminalDisplay *>();
                if (terminals.size() == 4) {
                    paneSplitter = splitter;
                    return true;
                }
            }
        }
        return false;
    }(), 10000);
    QVERIFY(paneSplitter);

    // Find the new display
    auto allTerminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(allTerminals.size(), 4);
    TerminalDisplay *newDisplay = nullptr;
    for (auto *td : allTerminals) {
        if (!existingTerminals.contains(td)) {
            newDisplay = td;
            break;
        }
    }
    QVERIFY2(newDisplay, "Expected to find a new TerminalDisplay after split");

    // The new pane should have focus
    QTRY_VERIFY_WITH_TIMEOUT(newDisplay->hasFocus(), 5000);

    // Kill the tmux session first
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testResizePropagatedToPty()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // 1. Setup tmux session with a two-pane horizontal split running bash
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("bash")), TmuxTestFixture::pane(QStringLiteral("bash"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);

    // 2. Attach Konsole
    auto initialLayout = TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("bash")), TmuxTestFixture::pane(QStringLiteral("bash"))});
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    TmuxTestFixture::applyKonsoleLayout(initialLayout, attach.mw->viewManager());

    // Find the two-pane splitter
    ViewSplitter *paneSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 2) {
                paneSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");
    QCOMPARE(paneSplitter->orientation(), Qt::Horizontal);

    auto *leftDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(0));
    auto *rightDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(1));
    QVERIFY(leftDisplay);
    QVERIFY(rightDisplay);

    // 3. Resize the splitter: make left pane significantly larger (3/4 vs 1/4)
    QList<int> sizes = paneSplitter->sizes();
    int total = sizes[0] + sizes[1];
    int newLeft = total * 3 / 4;
    int newRight = total - newLeft;
    paneSplitter->setSizes({newLeft, newRight});

    // Force display widgets to the new pixel sizes and send resize events
    int displayHeight = leftDisplay->height();
    leftDisplay->resize(newLeft, displayHeight);
    rightDisplay->resize(newRight, displayHeight);
    QResizeEvent leftResizeEvent(QSize(newLeft, displayHeight), leftDisplay->size());
    QResizeEvent rightResizeEvent(QSize(newRight, displayHeight), rightDisplay->size());
    QCoreApplication::sendEvent(leftDisplay, &leftResizeEvent);
    QCoreApplication::sendEvent(rightDisplay, &rightResizeEvent);
    QCoreApplication::processEvents();

    // Trigger splitterMoved signal (setSizes doesn't emit it automatically)
    Q_EMIT paneSplitter->splitterMoved(newLeft, 1);

    int expectedLeftCols = leftDisplay->columns();
    int expectedRightCols = rightDisplay->columns();

    // Verify the resize actually produced different column counts
    QVERIFY2(expectedLeftCols != expectedRightCols,
             qPrintable(QStringLiteral("Expected different column counts but both are %1").arg(expectedLeftCols)));

    // 4. Wait for tmux to process the layout change. Assert the ratio, not
    // absolute cell counts: TerminalDisplay::columns() excludes the display's
    // inner margin while tmux's pane_width is derived from the page-wide
    // window size (see TmuxResizeCoordinator::sendClientSize — measuring the
    // page instead of pane content rects is intentional; it prevents a
    // shrink feedback loop across focus swaps). The two values differ by
    // ~1 cell per pane, so an equality check is structurally wrong. Instead,
    // verify the splitter's 3:1 request propagated to tmux.
    QString lastPtyTmuxOutput;
    int lastPtyLeft = -1, lastPtyRight = -1;
    double lastPtyRatio = -1.0;
    QTRY_VERIFY2_WITH_TIMEOUT(
        [&]() {
            QProcess check;
            check.start(tmuxPath,
                        {QStringLiteral("-S"),
                         ctx.socketPath,
                         QStringLiteral("list-panes"),
                         QStringLiteral("-t"),
                         ctx.sessionName,
                         QStringLiteral("-F"),
                         QStringLiteral("#{pane_width}")});
            check.waitForFinished(3000);
            lastPtyTmuxOutput = QString::fromUtf8(check.readAllStandardOutput()).trimmed();
            QStringList paneWidths = lastPtyTmuxOutput.split(QLatin1Char('\n'));
            if (paneWidths.size() != 2)
                return false;
            lastPtyLeft = paneWidths[0].toInt();
            lastPtyRight = paneWidths[1].toInt();
            if (lastPtyLeft <= lastPtyRight)
                return false; // left must be the wider one (we set 3:1)
            // Ratio within 10% of 3:1.
            lastPtyRatio = double(lastPtyLeft) / double(lastPtyRight);
            return lastPtyRatio > 2.7 && lastPtyRatio < 3.3;
        }(),
        qPrintable(QStringLiteral("tmux list-panes: [%1] | parsed left=%2 right=%3 ratio=%4 | expectedLeftCols=%5 expectedRightCols=%6")
                       .arg(lastPtyTmuxOutput)
                       .arg(lastPtyLeft)
                       .arg(lastPtyRight)
                       .arg(lastPtyRatio)
                       .arg(expectedLeftCols)
                       .arg(expectedRightCols)),
        10000);

    // 5. Run 'stty size' in each pane and verify the PTY dimensions match the
    // sizes tmux reports — not TerminalDisplay::lines/columns(), which are
    // smaller by the display's inner margin. tmux's TIOCSWINSZ passes its own
    // pane dimensions through verbatim.
    QProcess paneList;
    paneList.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("list-panes"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("-F"),
                    QStringLiteral("#{pane_width} #{pane_height}")});
    QVERIFY(paneList.waitForFinished(3000));
    QStringList paneLines = QString::fromUtf8(paneList.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'));
    QCOMPARE(paneLines.size(), 2);
    QStringList p0 = paneLines[0].split(QLatin1Char(' '));
    QStringList p1 = paneLines[1].split(QLatin1Char(' '));
    const int leftW = p0[0].toInt();
    const int leftH = p0[1].toInt();
    const int rightW = p1[0].toInt();
    const int rightH = p1[1].toInt();

    QString lastSttyOutput;
    auto runSttyAndCheck = [&](const QString &paneTarget, int expectedLines, int expectedCols) -> bool {
        // Send stty size
        QProcess sendKeys;
        sendKeys.start(tmuxPath,
                       {QStringLiteral("-S"),
                        ctx.socketPath,
                        QStringLiteral("send-keys"),
                        QStringLiteral("-t"),
                        paneTarget,
                        QStringLiteral("-l"),
                        QStringLiteral("stty size\n")});
        if (!sendKeys.waitForFinished(3000)) return false;
        QTest::qWait(300);

        // Capture and check
        QProcess capture;
        capture.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("capture-pane"), QStringLiteral("-t"), paneTarget, QStringLiteral("-p")});
        capture.waitForFinished(3000);
        QString output = QString::fromUtf8(capture.readAllStandardOutput());
        lastSttyOutput = output;
        QString expected = QString::number(expectedLines) + QStringLiteral(" ") + QString::number(expectedCols);
        return output.contains(expected);
    };

    QTRY_VERIFY2_WITH_TIMEOUT(
        runSttyAndCheck(ctx.sessionName + QStringLiteral(":0.0"), leftH, leftW),
        qPrintable(
            QStringLiteral("pane 0 stty mismatch: expected '%1 %2' | tmux list-panes leftW=%3 leftH=%4 rightW=%5 rightH=%6 | last capture-pane output: [%7]")
                .arg(leftH)
                .arg(leftW)
                .arg(leftW)
                .arg(leftH)
                .arg(rightW)
                .arg(rightH)
                .arg(lastSttyOutput)),
        10000);
    QTRY_VERIFY2_WITH_TIMEOUT(
        runSttyAndCheck(ctx.sessionName + QStringLiteral(":0.1"), rightH, rightW),
        qPrintable(
            QStringLiteral("pane 1 stty mismatch: expected '%1 %2' | tmux list-panes leftW=%3 leftH=%4 rightW=%5 rightH=%6 | last capture-pane output: [%7]")
                .arg(rightH)
                .arg(rightW)
                .arg(leftW)
                .arg(leftH)
                .arg(rightW)
                .arg(rightH)
                .arg(lastSttyOutput)),
        10000);

    // Wait for any pending callbacks
    QTest::qWait(500);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testNestedResizePropagatedToPty()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // 1. Setup tmux session with a nested layout: left pane | [top-right / bottom-right]
    //    All panes run bash so we can check stty size.
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("bash"), 14, 7),
                                                                   TmuxTestFixture::vertical({TmuxTestFixture::pane(QStringLiteral("bash")),
                                                                                              TmuxTestFixture::pane(QStringLiteral("bash"))})}),
                                      tmuxPath,
                                      m_tmuxTmpDir.path(),
                                      ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // 2. Attach Konsole and apply the same layout
    auto initialLayout = TmuxTestFixture::horizontal(
        {TmuxTestFixture::pane(QStringLiteral("bash"), 14, 7),
         TmuxTestFixture::vertical({TmuxTestFixture::pane(QStringLiteral("bash")), TmuxTestFixture::pane(QStringLiteral("bash"))})});
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    TmuxTestFixture::applyKonsoleLayout(initialLayout, attach.mw->viewManager());

    // 3. Find the top-level splitter (horizontal: left | right-sub-splitter)
    ViewSplitter *topSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 3) {
                topSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(topSplitter, "Expected a ViewSplitter with 3 TerminalDisplay descendants");
    QCOMPARE(topSplitter->orientation(), Qt::Horizontal);
    QCOMPARE(topSplitter->count(), 2);

    auto *leftDisplay = ViewSplitter::terminalDisplayForWidget(topSplitter->widget(0));
    QVERIFY(leftDisplay);

    // The right child should be a nested vertical splitter
    auto *rightSplitter = qobject_cast<ViewSplitter *>(topSplitter->widget(1));
    QVERIFY2(rightSplitter, "Expected right child to be a ViewSplitter");
    QCOMPARE(rightSplitter->orientation(), Qt::Vertical);
    QCOMPARE(rightSplitter->count(), 2);

    auto *topRightDisplay = ViewSplitter::terminalDisplayForWidget(rightSplitter->widget(0));
    auto *bottomRightDisplay = ViewSplitter::terminalDisplayForWidget(rightSplitter->widget(1));
    QVERIFY(topRightDisplay);
    QVERIFY(bottomRightDisplay);

    // 4. Resize the NESTED (vertical) splitter: make top-right much larger
    QList<int> sizes = rightSplitter->sizes();
    int total = sizes[0] + sizes[1];
    int newTop = total * 3 / 4;
    int newBottom = total - newTop;
    rightSplitter->setSizes({newTop, newBottom});

    // Force display widgets to the new pixel sizes and send resize events
    int displayWidth = topRightDisplay->width();
    topRightDisplay->resize(displayWidth, newTop);
    bottomRightDisplay->resize(displayWidth, newBottom);
    QResizeEvent topResizeEvent(QSize(displayWidth, newTop), topRightDisplay->size());
    QResizeEvent bottomResizeEvent(QSize(displayWidth, newBottom), bottomRightDisplay->size());
    QCoreApplication::sendEvent(topRightDisplay, &topResizeEvent);
    QCoreApplication::sendEvent(bottomRightDisplay, &bottomResizeEvent);
    QCoreApplication::processEvents();

    // Compare the requested cell grid, not the pixel ratio: subtracting each
    // pane's chrome and rounding to whole rows can turn 3:1 pixels into 21:6
    // cells. Capture this before tmux's reply can resize the displays again.
    const int requestedTopLines = topRightDisplay->lines();
    const int requestedBottomLines = bottomRightDisplay->lines();
    QVERIFY(requestedTopLines > requestedBottomLines);

    // Trigger splitterMoved signal on the nested splitter
    Q_EMIT rightSplitter->splitterMoved(newTop, 1);

    QVERIFY2(topRightDisplay->lines() != bottomRightDisplay->lines(),
             qPrintable(QStringLiteral("Expected different line counts but both are %1").arg(topRightDisplay->lines())));

    // 5. Verify the requested nested split propagated to tmux exactly.
    auto readPaneHeights = [&]() -> QList<int> {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_height}")});
        check.waitForFinished(3000);
        QStringList paneHeights = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'));
        QList<int> heights;
        for (const QString &s : paneHeights)
            heights.append(s.toInt());
        return heights;
    };
    QList<int> lastNestedHeights;
    int lastNestedTopH = -1, lastNestedBotH = -1;
    QTRY_VERIFY2_WITH_TIMEOUT(
        [&]() {
            lastNestedHeights = readPaneHeights();
            if (lastNestedHeights.size() != 3)
                return false;
            // Pane order: %0 (left), %1 (top-right), %2 (bottom-right)
            lastNestedTopH = lastNestedHeights[1];
            lastNestedBotH = lastNestedHeights[2];
            return lastNestedTopH == requestedTopLines && lastNestedBotH == requestedBottomLines;
        }(),
        qPrintable(QStringLiteral("tmux pane heights: size=%1 h[0]=%2 h[1]=%3 h[2]=%4 | topH=%5 botH=%6 | requestedTop=%7 "
                                  "requestedBottom=%8 newTop=%9 newBottom=%10")
                       .arg(lastNestedHeights.size())
                       .arg(lastNestedHeights.size() > 0 ? lastNestedHeights[0] : -1)
                       .arg(lastNestedHeights.size() > 1 ? lastNestedHeights[1] : -1)
                       .arg(lastNestedHeights.size() > 2 ? lastNestedHeights[2] : -1)
                       .arg(lastNestedTopH)
                       .arg(lastNestedBotH)
                       .arg(requestedTopLines)
                       .arg(requestedBottomLines)
                       .arg(newTop)
                       .arg(newBottom)),
        10000);

    // 6. Run 'stty size' in each nested pane and verify the pty size reflects
    // the requested grid. tmux's TIOCSWINSZ passes its pane_height through verbatim, so
    // stty size matches pane_height (not display->lines()).
    QList<int> heights = readPaneHeights();
    QCOMPARE(heights.size(), 3);

    auto runSttyAndCheck = [&](const QString &paneTarget, int expectedLines) -> bool {
        QProcess sendKeys;
        sendKeys.start(tmuxPath,
                       {QStringLiteral("-S"),
                        ctx.socketPath,
                        QStringLiteral("send-keys"),
                        QStringLiteral("-t"),
                        paneTarget,
                        QStringLiteral("-l"),
                        QStringLiteral("stty size\n")});
        if (!sendKeys.waitForFinished(3000))
            return false;
        QTest::qWait(300);

        QProcess capture;
        capture.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("capture-pane"), QStringLiteral("-t"), paneTarget, QStringLiteral("-p")});
        capture.waitForFinished(3000);
        QString output = QString::fromUtf8(capture.readAllStandardOutput());
        // stty size emits "<lines> <cols>" on its own line; match the lines count.
        return output.contains(QRegularExpression(QStringLiteral("(^|\\n)%1\\s+\\d+").arg(expectedLines)));
    };

    QTRY_VERIFY_WITH_TIMEOUT(runSttyAndCheck(ctx.sessionName + QStringLiteral(":0.1"), heights[1]), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(runSttyAndCheck(ctx.sessionName + QStringLiteral(":0.2"), heights[2]), 10000);

    // Wait for any pending callbacks
    QTest::qWait(500);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}


void TmuxIntegrationTest::testTopLevelResizeWithNestedChild()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // Minimal 4-pane layout: left | center | [top-right / bottom-right]
    // 3-child top-level HSplit where the rightmost child is a nested VSplit.
    // Resizing the handle between center and the right column must propagate
    // correct absolute offsets and cross-axis dimensions to tmux.
    TmuxTestFixture::SessionContext ctx;
    auto layout = TmuxTestFixture::horizontal(
        {TmuxTestFixture::pane(QStringLiteral("bash"), 14, 7),
         TmuxTestFixture::pane(QStringLiteral("bash"), 14, 7),
         TmuxTestFixture::vertical({TmuxTestFixture::pane(QStringLiteral("bash")), TmuxTestFixture::pane(QStringLiteral("bash"))})});
    TmuxTestFixture::setupTmuxSession(layout, tmuxPath, m_tmuxTmpDir.path(), ctx);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    TmuxTestFixture::applyKonsoleLayout(layout, attach.mw->viewManager());

    // Find the splitter with 4 displays
    ViewSplitter *topSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 4) {
                topSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(topSplitter, "Expected a ViewSplitter with 4 TerminalDisplay descendants");
    QCOMPARE(topSplitter->orientation(), Qt::Horizontal);
    QCOMPARE(topSplitter->count(), 3);

    // Record initial tmux pane widths
    QProcess initialCheck;
    initialCheck.start(tmuxPath,
                       {QStringLiteral("-S"),
                        ctx.socketPath,
                        QStringLiteral("list-panes"),
                        QStringLiteral("-t"),
                        ctx.sessionName,
                        QStringLiteral("-F"),
                        QStringLiteral("#{pane_id} #{pane_width} #{pane_height}")});
    initialCheck.waitForFinished(3000);
    QString initialPanesStr = QString::fromUtf8(initialCheck.readAllStandardOutput()).trimmed();

    // Parse initial widths per pane ID
    QMap<QString, int> initialWidths;
    for (const auto &line : initialPanesStr.split(QLatin1Char('\n'))) {
        QStringList parts = line.split(QLatin1Char(' '));
        if (parts.size() == 3) {
            initialWidths[parts[0]] = parts[1].toInt();
        }
    }

    // Resize: shift space from right column to center
    QList<int> sizes = topSplitter->sizes();
    QCOMPARE(sizes.size(), 3);
    int shift = sizes[2] / 3;
    sizes[1] += shift;
    sizes[2] -= shift;
    topSplitter->setSizes(sizes);

    // Force resize events on all displays
    auto allDisplays = topSplitter->findChildren<TerminalDisplay *>();
    for (auto *d : allDisplays) {
        QResizeEvent ev(d->size(), d->size());
        QCoreApplication::sendEvent(d, &ev);
    }
    QCoreApplication::processEvents();

    Q_EMIT topSplitter->splitterMoved(sizes[0] + sizes[1], 2);

    // The key assertion: after the splitter drag, tmux pane widths should change.
    // With the bug (wrong offsets/cross-axis), tmux rejects or ignores the layout.
    // Wait for tmux to accept the new layout and verify widths changed.
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_id} #{pane_width} #{pane_height}")});
        check.waitForFinished(3000);
        QStringList panes = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'));
        if (panes.size() != 4) return false;

        // Check that at least one pane's width changed from initial
        bool anyChanged = false;
        for (const auto &line : panes) {
            QStringList parts = line.split(QLatin1Char(' '));
            if (parts.size() != 3) return false;
            QString paneId = parts[0];
            int width = parts[1].toInt();
            if (initialWidths.contains(paneId) && width != initialWidths[paneId]) {
                anyChanged = true;
            }
        }
        return anyChanged;
    }(), 10000);

    // Now verify the dimensions match the layout we sent.
    // Query tmux for the window layout string and verify it parses correctly.
    QProcess layoutCheck;
    layoutCheck.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctx.socketPath,
                       QStringLiteral("display-message"),
                       QStringLiteral("-t"),
                       ctx.sessionName,
                       QStringLiteral("-p"),
                       QStringLiteral("#{window_layout}")});
    layoutCheck.waitForFinished(3000);
    QString tmuxLayout = QString::fromUtf8(layoutCheck.readAllStandardOutput()).trimmed();
    QVERIFY2(!tmuxLayout.isEmpty(), "tmux should report a valid window layout");

    QTest::qWait(500);
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testNestedResizeSurvivesFocusCycle()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    const QString scriptPath = QStandardPaths::findExecutable(QStringLiteral("script"));
    if (scriptPath.isEmpty()) {
        QSKIP("script command not found.");
    }

    // 4-pane nested layout: left | center | [top-right / bottom-right]
    // Resize, then cycle through smaller-client attach/detach,
    // verify the resized layout is preserved after recovery.
    TmuxTestFixture::SessionContext ctx;
    auto layout = TmuxTestFixture::horizontal(
        {TmuxTestFixture::pane(QStringLiteral("bash"), 14, 7),
         TmuxTestFixture::pane(QStringLiteral("bash"), 14, 7),
         TmuxTestFixture::vertical({TmuxTestFixture::pane(QStringLiteral("bash")), TmuxTestFixture::pane(QStringLiteral("bash"))})});
    TmuxTestFixture::setupTmuxSession(layout, tmuxPath, m_tmuxTmpDir.path(), ctx);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    TmuxTestFixture::applyKonsoleLayout(layout, attach.mw->viewManager());

    // Find the splitter with 4 displays
    ViewSplitter *topSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 4) {
                topSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(topSplitter, "Expected a ViewSplitter with 4 TerminalDisplay descendants");
    QCOMPARE(topSplitter->orientation(), Qt::Horizontal);
    QCOMPARE(topSplitter->count(), 3);

    // 1. Resize: shift space from right column to center
    QList<int> sizes = topSplitter->sizes();
    QCOMPARE(sizes.size(), 3);
    int shift = sizes[2] / 3;
    sizes[1] += shift;
    sizes[2] -= shift;
    topSplitter->setSizes(sizes);

    auto allDisplays = topSplitter->findChildren<TerminalDisplay *>();
    for (auto *d : allDisplays) {
        QResizeEvent ev(d->size(), d->size());
        QCoreApplication::sendEvent(d, &ev);
    }
    QCoreApplication::processEvents();

    Q_EMIT topSplitter->splitterMoved(sizes[0] + sizes[1], 2);

    // Wait for tmux to accept the resized layout
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_width}")});
        check.waitForFinished(3000);
        QStringList widths = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'));
        if (widths.size() != 4) return false;
        // Initially all panes were 26 wide; after resize at least one should differ
        for (const auto &w : widths) {
            if (w.toInt() != 26) return true;
        }
        return false;
    }(), 10000);

    // Record the post-resize layout from tmux
    QProcess layoutCheck;
    layoutCheck.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctx.socketPath,
                       QStringLiteral("display-message"),
                       QStringLiteral("-t"),
                       ctx.sessionName,
                       QStringLiteral("-p"),
                       QStringLiteral("#{window_layout}")});
    layoutCheck.waitForFinished(3000);
    QString postResizeLayout = QString::fromUtf8(layoutCheck.readAllStandardOutput()).trimmed();
    QVERIFY(!postResizeLayout.isEmpty());

    // Record post-resize pane dimensions
    QProcess dimsCheck;
    dimsCheck.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_id} #{pane_width} #{pane_height}")});
    dimsCheck.waitForFinished(3000);
    QString postResizeDims = QString::fromUtf8(dimsCheck.readAllStandardOutput()).trimmed();

    // 2. Attach a smaller client to constrain the layout
    QProcess scriptProc;
    scriptProc.start(
        scriptPath,
        {
            QStringLiteral("-q"),
            QStringLiteral("-c"),
            // TERM=xterm so tmux's terminfo lookup succeeds. In CI's
            // archlinux container the inherited environment has TERM unset
            // (no controlling terminal), so the spawned `tmux attach` would
            // bail with "open terminal failed: terminal does not support
            // clear", the second client never connects, and the
            // list-clients QTRY_VERIFY below times out.
            QStringLiteral("stty cols 40 rows 12; TERM=xterm ") + tmuxPath + QStringLiteral(" -S ") + ctx.socketPath + QStringLiteral(" attach -t ") + ctx.sessionName,
            QStringLiteral("/dev/null"),
        });
    QVERIFY(scriptProc.waitForStarted(5000));

    // Wait for the smaller client to be visible
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-clients"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{client_width}x#{client_height}")});
        check.waitForFinished(3000);
        QStringList clients = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        return clients.size() >= 2;
    }(), 10000);

    // Wait for layout to shrink
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("display-message"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-p"),
                     QStringLiteral("#{window_layout}")});
        check.waitForFinished(3000);
        QString layout = QString::fromUtf8(check.readAllStandardOutput()).trimmed();
        return layout != postResizeLayout;
    }(), 10000);

    QProcess constrainedCheck;
    constrainedCheck.start(tmuxPath,
                           {QStringLiteral("-S"),
                            ctx.socketPath,
                            QStringLiteral("display-message"),
                            QStringLiteral("-t"),
                            ctx.sessionName,
                            QStringLiteral("-p"),
                            QStringLiteral("#{window_layout}")});
    constrainedCheck.waitForFinished(3000);
    QString constrainedLayout = QString::fromUtf8(constrainedCheck.readAllStandardOutput()).trimmed();

    // 3. Kill the smaller client — layout should recover
    scriptProc.terminate();
    scriptProc.waitForFinished(5000);
    if (scriptProc.state() != QProcess::NotRunning) {
        scriptProc.kill();
        scriptProc.waitForFinished(3000);
    }

    // Wait for only one client to remain
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-clients"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{client_name}")});
        check.waitForFinished(3000);
        QStringList clients = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        return clients.size() == 1;
    }(), 10000);

    // Process events so Konsole reacts to %client-detached → refreshClientCount
    QTest::qWait(500);
    QCoreApplication::processEvents();

    // Simulate Konsole regaining focus: in offscreen mode isActiveWindow() is
    // always false, so constraints are never cleared automatically.  Manually
    // clear constraints on the TabPageWidget and emit focusChanged to trigger
    // sendClientSize, mimicking what happens when the user clicks the window.
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *page = attach.container->tabPageAt(i);
        if (page && page->isConstrained()) {
            page->clearConstrainedSize();
        }
    }
    Q_EMIT qApp->focusChanged(nullptr, nullptr);
    QTest::qWait(200);
    QCoreApplication::processEvents();

    // Now do the resize again on the recovered layout.
    // The widget sizes may differ from the initial run (offscreen doesn't
    // resize widgets back to original proportions), but the point is that
    // buildLayoutNode produces a valid layout string and tmux accepts it.
    topSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 4) {
                topSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(topSplitter, "Expected splitter with 4 displays after focus cycle");

    sizes = topSplitter->sizes();
    QCOMPARE(sizes.size(), 3);
    shift = sizes[2] / 3;
    sizes[1] += shift;
    sizes[2] -= shift;
    topSplitter->setSizes(sizes);

    // The wrapper QWidgets around each display take the splitter's child
    // sizes, but display->sizeHint() is fixed by setSize() so QVBoxLayout
    // won't shrink the display below its hint. Explicitly resize each leaf
    // to the wrapper's allotment so display->columns() reflects the new
    // pixel width — buildLayoutNode reads columns() to encode the layout
    // sent to tmux.
    auto resizeDisplaysToWrappers = [&](ViewSplitter *root) {
        const auto displaysInRoot = root->findChildren<TerminalDisplay *>();
        for (auto *d : displaysInRoot) {
            auto *wrapper = ViewSplitter::containerWidgetForDisplay(d);
            if (wrapper && wrapper != d) {
                const QSize target = wrapper->size();
                const QSize oldSize = d->size();
                d->resize(target);
                QResizeEvent ev(target, oldSize);
                QCoreApplication::sendEvent(d, &ev);
            }
        }
    };
    resizeDisplaysToWrappers(topSplitter);
    QCoreApplication::processEvents();

    Q_EMIT topSplitter->splitterMoved(sizes[0] + sizes[1], 2);

    // 4. Verify tmux accepts the post-focus-cycle resize.
    // The constrained layout shrank pane widths; after recovery and re-resize,
    // at least one pane should have a width different from the constrained state.
    QProcess constrainedDimsCheck;
    constrainedDimsCheck.start(tmuxPath,
                               {QStringLiteral("-S"),
                                ctx.socketPath,
                                QStringLiteral("list-panes"),
                                QStringLiteral("-t"),
                                ctx.sessionName,
                                QStringLiteral("-F"),
                                QStringLiteral("#{pane_id} #{pane_width}")});
    constrainedDimsCheck.waitForFinished(3000);
    QString constrainedDimsStr = QString::fromUtf8(constrainedDimsCheck.readAllStandardOutput()).trimmed();

    // Parse constrained widths
    QMap<QString, int> constrainedWidths;
    for (const auto &line : constrainedDimsStr.split(QLatin1Char('\n'))) {
        QStringList parts = line.split(QLatin1Char(' '));
        if (parts.size() == 2) {
            constrainedWidths[parts[0]] = parts[1].toInt();
        }
    }

    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_id} #{pane_width} #{pane_height}")});
        check.waitForFinished(3000);
        QStringList panes = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'));
        if (panes.size() != 4) return false;

        bool anyChanged = false;
        for (const auto &line : panes) {
            QStringList parts = line.split(QLatin1Char(' '));
            if (parts.size() != 3) return false;
            QString paneId = parts[0];
            int width = parts[1].toInt();
            if (constrainedWidths.contains(paneId) && width != constrainedWidths[paneId]) {
                anyChanged = true;
            }
        }
        return anyChanged;
    }(), 15000);

    // Verify the layout string is valid and accepted by tmux
    QProcess recoveredCheck;
    recoveredCheck.start(tmuxPath,
                         {QStringLiteral("-S"),
                          ctx.socketPath,
                          QStringLiteral("display-message"),
                          QStringLiteral("-t"),
                          ctx.sessionName,
                          QStringLiteral("-p"),
                          QStringLiteral("#{window_layout}")});
    recoveredCheck.waitForFinished(3000);
    QString recoveredLayout = QString::fromUtf8(recoveredCheck.readAllStandardOutput()).trimmed();
    QVERIFY2(recoveredLayout != constrainedLayout, "Layout should differ from constrained state after focus recovery");

    QTest::qWait(500);
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testForcedSizeFromSmallerClient()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    const QString scriptPath = QStandardPaths::findExecutable(QStringLiteral("script"));
    if (scriptPath.isEmpty()) {
        QSKIP("script command not found.");
    }

    // 1. Setup tmux session with a single pane large enough for the test's
    //    initialColumns >= 40 and initialLines >= 12 assertions, plus strict
    //    shrinkage past the stty 40x12 smaller client.
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx, 42, 12);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // 2. Attach Konsole via control mode
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // 3. Apply large layout so widgets are sized generously
    auto layoutSpec = TmuxTestFixture::pane(QStringLiteral(""), 42, 12);
    TmuxTestFixture::applyKonsoleLayout(layoutSpec, attach.mw->viewManager());

    // 4. Find the pane display and verify initial state (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    auto paneViews = paneSession->views();
    QVERIFY(!paneViews.isEmpty());
    auto *display = qobject_cast<TerminalDisplay *>(paneViews.first());
    QVERIFY(display);

    int initialColumns = display->columns();
    int initialLines = display->lines();
    QVERIFY2(initialColumns >= 40, qPrintable(QStringLiteral("Expected initial columns >= 40 but got %1").arg(initialColumns)));
    QVERIFY2(initialLines >= 12, qPrintable(QStringLiteral("Expected initial lines >= 12 but got %1").arg(initialLines)));

    // Record the widget pixel size before the smaller client attaches
    QSize originalPixelSize = display->size();
    // 5. Attach a second smaller tmux client using script to provide a pty
    QProcess scriptProc;
    scriptProc.start(
        scriptPath,
        {
            QStringLiteral("-q"),
            QStringLiteral("-c"),
            // TERM=xterm so tmux's terminfo lookup succeeds. In CI's
            // archlinux container the inherited environment has TERM unset
            // (no controlling terminal), so the spawned `tmux attach` would
            // bail with "open terminal failed: terminal does not support
            // clear", the second client never connects, and the
            // list-clients QTRY_VERIFY below times out.
            QStringLiteral("stty cols 40 rows 12; TERM=xterm ") + tmuxPath + QStringLiteral(" -S ") + ctx.socketPath + QStringLiteral(" attach -t ") + ctx.sessionName,
            QStringLiteral("/dev/null"),
        });
    QVERIFY(scriptProc.waitForStarted(5000));

    // Wait for the second client to actually appear in tmux
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-clients"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{client_width}x#{client_height}")});
        check.waitForFinished(3000);
        QStringList clients = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        return clients.size() >= 2;
    }(), 10000);

    // 6. Wait for %layout-change to propagate — poll display->columns() until it shrinks
    QTRY_VERIFY_WITH_TIMEOUT(display->columns() < initialColumns, 15000);

    // 7. Assert grid size matches the smaller client (40x12 minus status bar)
    QVERIFY2(display->columns() <= 40,
             qPrintable(QStringLiteral("Expected columns <= 40 but got %1").arg(display->columns())));
    QVERIFY2(display->lines() <= 12,
             qPrintable(QStringLiteral("Expected lines <= 12 but got %1").arg(display->lines())));

    // 8. Assert the TabPageWidget is constrained (the whole layout moves to top-left)
    auto *topSplitter = ViewSplitter::parentSplitterForDisplay(display);
    QVERIFY(topSplitter);
    while (auto *parentSplitter = qobject_cast<ViewSplitter *>(topSplitter->parentWidget())) {
        topSplitter = parentSplitter;
    }
    auto *page = qobject_cast<TabPageWidget *>(topSplitter->parentWidget());
    QVERIFY2(page, "Expected top-level splitter to be inside a TabPageWidget");
    QVERIFY2(page->isConstrained(), "Expected TabPageWidget to be constrained");
    QSize constrained = page->constrainedSize();
    QVERIFY2(constrained.width() < originalPixelSize.width()
                 || constrained.height() < originalPixelSize.height(),
             qPrintable(QStringLiteral("Expected constrained size smaller than %1x%2, got %3x%4")
                            .arg(originalPixelSize.width()).arg(originalPixelSize.height())
                            .arg(constrained.width()).arg(constrained.height())));

    // 9. Cleanup: kill the background script process
    scriptProc.terminate();
    scriptProc.waitForFinished(5000);
    if (scriptProc.state() != QProcess::NotRunning) {
        scriptProc.kill();
        scriptProc.waitForFinished(3000);
    }

    // Kill tmux session early to avoid layout-change during teardown
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testForcedSizeFromSmallerClientMultiPane()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    const QString scriptPath = QStandardPaths::findExecutable(QStringLiteral("script"));
    if (scriptPath.isEmpty()) {
        QSKIP("script command not found.");
    }

    // 1. Setup tmux session with two horizontal panes large enough for the
    //    test's initial{Left,Right}Cols >= 20 assertions.
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60"), 20, 3), TmuxTestFixture::pane(QStringLiteral("sleep 60"), 20, 3)}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // 2. Attach Konsole via control mode
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // 3. Apply large layout so widgets are sized generously
    auto layoutSpec = TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral(""), 20, 3), TmuxTestFixture::pane(QStringLiteral(""), 20, 3)});
    TmuxTestFixture::applyKonsoleLayout(layoutSpec, attach.mw->viewManager());

    // 4. Find the splitter with 2 TerminalDisplay children
    ViewSplitter *paneSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 2) {
                paneSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");

    auto *leftDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(0));
    auto *rightDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(1));
    QVERIFY(leftDisplay);
    QVERIFY(rightDisplay);

    int initialLeftCols = leftDisplay->columns();
    int initialRightCols = rightDisplay->columns();
    QSize originalLeftPixelSize = leftDisplay->size();
    QSize originalRightPixelSize = rightDisplay->size();

    QVERIFY2(initialLeftCols >= 20, qPrintable(QStringLiteral("Expected left columns >= 20 but got %1").arg(initialLeftCols)));
    QVERIFY2(initialRightCols >= 20, qPrintable(QStringLiteral("Expected right columns >= 20 but got %1").arg(initialRightCols)));

    // 5. Attach a second smaller tmux client using script to provide a pty
    QProcess scriptProc;
    scriptProc.start(
        scriptPath,
        {
            QStringLiteral("-q"),
            QStringLiteral("-c"),
            // TERM=xterm so tmux's terminfo lookup succeeds. In CI's
            // archlinux container the inherited environment has TERM unset
            // (no controlling terminal), so the spawned `tmux attach` would
            // bail with "open terminal failed: terminal does not support
            // clear", the second client never connects, and the
            // list-clients QTRY_VERIFY below times out.
            QStringLiteral("stty cols 40 rows 12; TERM=xterm ") + tmuxPath + QStringLiteral(" -S ") + ctx.socketPath + QStringLiteral(" attach -t ") + ctx.sessionName,
            QStringLiteral("/dev/null"),
        });
    QVERIFY(scriptProc.waitForStarted(5000));

    // Wait for the second client to actually appear in tmux
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-clients"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{client_width}x#{client_height}")});
        check.waitForFinished(3000);
        QStringList clients = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        return clients.size() >= 2;
    }(), 10000);

    // 6. Wait for %layout-change to propagate — both panes should shrink
    QTRY_VERIFY_WITH_TIMEOUT(leftDisplay->columns() < initialLeftCols || rightDisplay->columns() < initialRightCols, 15000);

    // 7. Assert forced grid sizes are smaller — total width should be <= 40
    int totalCols = leftDisplay->columns() + 1 + rightDisplay->columns(); // +1 for separator
    QVERIFY2(totalCols <= 40,
             qPrintable(QStringLiteral("Expected total columns <= 40 but got %1 (%2 + 1 + %3)")
                            .arg(totalCols).arg(leftDisplay->columns()).arg(rightDisplay->columns())));
    QVERIFY2(leftDisplay->lines() <= 12,
             qPrintable(QStringLiteral("Expected left lines <= 12 but got %1").arg(leftDisplay->lines())));
    QVERIFY2(rightDisplay->lines() <= 12,
             qPrintable(QStringLiteral("Expected right lines <= 12 but got %1").arg(rightDisplay->lines())));

    // 8. Assert the TabPageWidget is constrained (the whole layout moves to top-left)
    auto *page = qobject_cast<TabPageWidget *>(paneSplitter->parentWidget());
    QVERIFY2(page, "Expected splitter to be inside a TabPageWidget");
    QVERIFY2(page->isConstrained(), "Expected TabPageWidget to be constrained");
    QSize constrained = page->constrainedSize();
    QVERIFY2(constrained.width() < originalLeftPixelSize.width() + originalRightPixelSize.width()
                 || constrained.height() < originalLeftPixelSize.height(),
             qPrintable(QStringLiteral("Expected constrained size to shrink, got %1x%2")
                            .arg(constrained.width()).arg(constrained.height())));

    // 9. Cleanup: kill the background script process
    scriptProc.terminate();
    scriptProc.waitForFinished(5000);
    if (scriptProc.state() != QProcess::NotRunning) {
        scriptProc.kill();
        scriptProc.waitForFinished(3000);
    }

    // Kill tmux session early to avoid layout-change during teardown
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testClearScrollbackSyncToTmux()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // 1. Setup tmux session with a single pane running bash
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // 2. Generate scrollback content
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("for i in $(seq 1 200); do echo \"SCROLLBACK_LINE_$i\"; done"),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);

    QTest::qWait(500);

    // 3. Check tmux server-side scrollback size
    auto getTmuxHistorySize = [&]() -> int {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("display-message"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-p"),
                     QStringLiteral("#{history_size}")});
        check.waitForFinished(3000);
        return QString::fromUtf8(check.readAllStandardOutput()).trimmed().toInt();
    };

    QVERIFY2(getTmuxHistorySize() > 0, "Expected tmux history_size > 0 before attach");

    // 4. Attach Konsole
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    QTest::qWait(2000);

    QVERIFY2(getTmuxHistorySize() > 0, "Expected history_size > 0 after attach");

    // 5. requestClearHistory clears scrollback only, visible content remains
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);

    controller->requestClearHistory(paneSession);

    QTRY_VERIFY_WITH_TIMEOUT(getTmuxHistorySize() == 0, 5000);

    // Visible content should still show recent output
    auto captureTmuxPane = [&]() -> QString {
        QProcess capture;
        capture.start(tmuxPath,
                      {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("capture-pane"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-p")});
        capture.waitForFinished(3000);
        return QString::fromUtf8(capture.readAllStandardOutput());
    };

    QString visible = captureTmuxPane();
    QVERIFY2(visible.contains(QStringLiteral("SCROLLBACK_LINE_200")),
             qPrintable(QStringLiteral("Expected visible pane to still contain recent output, got: ") + visible));

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testClearScrollbackAndResetSyncToTmux()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // 1. Setup tmux session with a single pane running bash
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // 2. Generate scrollback content
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("for i in $(seq 1 200); do echo \"SCROLLBACK_LINE_$i\"; done"),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);

    QTest::qWait(500);

    auto getTmuxHistorySize = [&]() -> int {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("display-message"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-p"),
                     QStringLiteral("#{history_size}")});
        check.waitForFinished(3000);
        return QString::fromUtf8(check.readAllStandardOutput()).trimmed().toInt();
    };

    auto captureTmuxPane = [&]() -> QString {
        QProcess capture;
        capture.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctx.socketPath,
                       QStringLiteral("capture-pane"),
                       QStringLiteral("-t"),
                       ctx.sessionName,
                       QStringLiteral("-p"),
                       QStringLiteral("-S"),
                       QStringLiteral("-")});
        capture.waitForFinished(3000);
        return QString::fromUtf8(capture.readAllStandardOutput());
    };

    QVERIFY2(getTmuxHistorySize() > 0, "Expected tmux history_size > 0 before attach");

    // 3. Attach Konsole
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    QTest::qWait(2000);

    QVERIFY2(getTmuxHistorySize() > 0, "Expected history_size > 0 after attach");

    // 4. requestClearHistoryAndReset clears visible screen AND scrollback
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);

    controller->requestClearHistoryAndReset(paneSession);

    // Wait for both commands to take effect
    QTRY_VERIFY_WITH_TIMEOUT(getTmuxHistorySize() == 0, 5000);

    // Visible content should no longer contain the output lines
    QString allContent = captureTmuxPane();
    QVERIFY2(!allContent.contains(QStringLiteral("SCROLLBACK_LINE_")),
             qPrintable(QStringLiteral("Expected all SCROLLBACK_LINE content to be cleared, got: ") + allContent));

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);

    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxZoomFromKonsole()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Setup 2-pane tmux session
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto layoutSpec = TmuxTestFixture::horizontal({TmuxTestFixture::pane(), TmuxTestFixture::pane()});
    TmuxTestFixture::applyKonsoleLayout(layoutSpec, attach.mw->viewManager());

    // Find the splitter with 2 displays
    ViewSplitter *paneSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 2) {
                paneSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");
    QVERIFY(!paneSplitter->terminalMaximized());

    // Find a pane session and its controller (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    int paneId = controller->paneIdForSession(paneSession);
    QVERIFY(paneId >= 0);

    // Trigger zoom via requestToggleZoomPane (simulates Konsole's maximize action)
    controller->requestToggleZoomPane(paneId);

    // Wait for tmux to report zoomed state
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("display-message"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-p"),
                     QStringLiteral("#{window_zoomed_flag}")});
        check.waitForFinished(3000);
        return QString::fromUtf8(check.readAllStandardOutput()).trimmed() == QStringLiteral("1");
    }(), 10000);

    // Verify Konsole splitter is maximized
    QTRY_VERIFY_WITH_TIMEOUT(paneSplitter->terminalMaximized(), 5000);

    // Trigger unzoom
    controller->requestToggleZoomPane(paneId);

    // Wait for tmux to report unzoomed state
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("display-message"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-p"),
                     QStringLiteral("#{window_zoomed_flag}")});
        check.waitForFinished(3000);
        return QString::fromUtf8(check.readAllStandardOutput()).trimmed() == QStringLiteral("0");
    }(), 10000);

    // Verify Konsole splitter is no longer maximized
    QTRY_VERIFY_WITH_TIMEOUT(!paneSplitter->terminalMaximized(), 5000);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxZoomFromTmux()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Setup 2-pane tmux session
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto layoutSpec = TmuxTestFixture::horizontal({TmuxTestFixture::pane(), TmuxTestFixture::pane()});
    TmuxTestFixture::applyKonsoleLayout(layoutSpec, attach.mw->viewManager());

    // Find the splitter with 2 displays
    ViewSplitter *paneSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 2) {
                paneSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");
    QVERIFY(!paneSplitter->terminalMaximized());

    // Zoom from tmux externally
    QProcess zoomProc;
    zoomProc.start(tmuxPath,
                   {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("resize-pane"), QStringLiteral("-Z"), QStringLiteral("-t"), ctx.sessionName});
    QVERIFY(zoomProc.waitForFinished(5000));
    QCOMPARE(zoomProc.exitCode(), 0);

    // Wait for Konsole to show maximized state
    QTRY_VERIFY_WITH_TIMEOUT(paneSplitter->terminalMaximized(), 10000);

    // Unzoom from tmux
    QProcess unzoomProc;
    unzoomProc.start(tmuxPath,
                     {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("resize-pane"), QStringLiteral("-Z"), QStringLiteral("-t"), ctx.sessionName});
    QVERIFY(unzoomProc.waitForFinished(5000));
    QCOMPARE(unzoomProc.exitCode(), 0);

    // Wait for Konsole to restore all panes
    QTRY_VERIFY_WITH_TIMEOUT(!paneSplitter->terminalMaximized(), 10000);

    // Re-find the splitter (layout apply may have replaced it)
    paneSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 2) {
                paneSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children after unzoom");

    // Verify both displays are not explicitly hidden (isHidden() checks the widget's
    // own visibility flag, unlike isVisible() which also checks all ancestors).
    // In the offscreen test the pane tab may not be the active tab, so isVisible()
    // can return false even though the displays are not hidden.
    auto terminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(terminals.size(), 2);
    for (auto *td : terminals) {
        QVERIFY2(!td->isHidden(), "Expected both terminal displays to not be hidden after unzoom");
    }

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxZoomSurvivesLayoutChanges()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Small 2-pane layout — each pane is only ~20 columns wide, so the zoomed
    // display should clearly expand beyond that when maximized.
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Exercise a shown frame so Qt actually reallocates space to the zoomed
    // pane; a hidden splitter can become maximized without resizing its grid.
    attach.mw->resize(900, 600);
    attach.mw->show();
    QTRY_COMPARE_WITH_TIMEOUT(attach.mw->viewManager()->sessions().size(), 2, 10000);

    // Find the splitter with 2 displays
    ViewSplitter *paneSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 2) {
                paneSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");

    // Find a pane session and record its pre-zoom display width (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    auto paneViews = paneSession->views();
    QVERIFY(!paneViews.isEmpty());
    auto *zoomedDisplay = qobject_cast<TerminalDisplay *>(paneViews.first());
    QVERIFY(zoomedDisplay);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    const int paneId = controller->paneIdForSession(paneSession);
    QVERIFY(paneId >= 0);
    QTRY_VERIFY_WITH_TIMEOUT(zoomedDisplay->columns() > 14, 10000);
    int preZoomColumns = zoomedDisplay->columns();

    // Zoom from tmux
    QProcess zoomProc;
    zoomProc.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("resize-pane"),
                    QStringLiteral("-Z"),
                    QStringLiteral("-t"),
                    QLatin1Char('%') + QString::number(paneId)});
    QVERIFY(zoomProc.waitForFinished(5000));
    QCOMPARE(zoomProc.exitCode(), 0);

    // Wait for Konsole to enter maximized state
    QTRY_VERIFY_WITH_TIMEOUT(paneSplitter->terminalMaximized(), 10000);

    // Maximized state is set before the asynchronous terminal resize completes.
    // Wait for the grid to expand before recording the size to preserve.
    QTRY_VERIFY_WITH_TIMEOUT(zoomedDisplay->columns() > preZoomColumns, 10000);
    int zoomedColumns = zoomedDisplay->columns();
    int zoomedLines = zoomedDisplay->lines();

    // Wait for several %layout-change notifications to arrive (the title refresh
    // timer fires every 2 seconds and can trigger layout-change echo-backs).
    QTest::qWait(5000);
    QCoreApplication::processEvents();

    // The key assertion: the zoomed display's grid size must not have been
    // shrunk by setForcedSize from a layout-change while zoomed.
    QVERIFY2(paneSplitter->terminalMaximized(), "Expected splitter to still be maximized after layout changes");
    QVERIFY2(zoomedDisplay->columns() == zoomedColumns,
             qPrintable(QStringLiteral("Expected zoomed columns to remain %1 but got %2 (pre-zoom was %3)")
                            .arg(zoomedColumns).arg(zoomedDisplay->columns()).arg(preZoomColumns)));
    QVERIFY2(zoomedDisplay->lines() == zoomedLines,
             qPrintable(QStringLiteral("Expected zoomed lines to remain %1 but got %2")
                            .arg(zoomedLines).arg(zoomedDisplay->lines())));

    // Unzoom must restore both terminal containers and the split pane's grid.
    zoomProc.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("resize-pane"),
                    QStringLiteral("-Z"),
                    QStringLiteral("-t"),
                    QLatin1Char('%') + QString::number(paneId)});
    QVERIFY(zoomProc.waitForFinished(5000));
    QCOMPARE(zoomProc.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(!paneSplitter->terminalMaximized(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(zoomedDisplay->columns(), preZoomColumns, 10000);
    for (auto *display : paneSplitter->findChildren<TerminalDisplay *>()) {
        QVERIFY(display->isVisible());
        QVERIFY(ViewSplitter::containerWidgetForDisplay(display)->isVisible());
    }

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

namespace
{
bool tmuxWindowZoomed(const QString &tmuxPath, const QString &socketPath, const QString &sessionName)
{
    QProcess check;
    check.start(tmuxPath,
                {QStringLiteral("-S"),
                 socketPath,
                 QStringLiteral("display-message"),
                 QStringLiteral("-t"),
                 sessionName,
                 QStringLiteral("-p"),
                 QStringLiteral("#{window_zoomed_flag}")});
    check.waitForFinished(3000);
    return QString::fromUtf8(check.readAllStandardOutput()).trimmed() == QStringLiteral("1");
}

ViewSplitter *findTwoPaneSplitter(TabbedViewContainer *container)
{
    for (int i = 0; i < container->count(); ++i) {
        auto *splitter = container->viewSplitterAt(i);
        if (splitter && splitter->findChildren<TerminalDisplay *>().size() == 2) {
            return splitter;
        }
    }
    return nullptr;
}
} // namespace

// Pressing Ctrl+Shift+E on a tmux-attached pane should zoom it on the tmux
// side, not only maximize locally. Kmux's splitter maximization and tmux's
// window_zoomed_flag must agree after the keypress, and toggling again must
// return both to the unzoomed/unmaximized state.
void TmuxIntegrationTest::testCtrlShiftEBoundToTmuxZoom()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto layoutSpec = TmuxTestFixture::horizontal({TmuxTestFixture::pane(), TmuxTestFixture::pane()});
    TmuxTestFixture::applyKonsoleLayout(layoutSpec, attach.mw->viewManager());

    ViewSplitter *paneSplitter = findTwoPaneSplitter(attach.container);
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");
    QVERIFY(!paneSplitter->terminalMaximized());
    QVERIFY(!tmuxWindowZoomed(tmuxPath, ctx.socketPath, ctx.sessionName));

    // Focus the active pane's display so the shortcut resolves against it.
    auto *display = paneSplitter->activeTerminalDisplay();
    QVERIFY(display);
    display->setFocus(Qt::OtherFocusReason);
    QTRY_COMPARE_WITH_TIMEOUT(QApplication::focusWidget(), static_cast<QWidget *>(display), 5000);

    // Ctrl+Shift+E: must zoom tmux AND maximize kmux.
    QTest::keyClick(display, Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);

    QTRY_VERIFY_WITH_TIMEOUT(tmuxWindowZoomed(tmuxPath, ctx.socketPath, ctx.sessionName), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(paneSplitter->terminalMaximized(), 10000);

    // Ctrl+Shift+E again: unzoom tmux AND unmaximize kmux.
    QTest::keyClick(display, Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);

    QTRY_VERIFY_WITH_TIMEOUT(!tmuxWindowZoomed(tmuxPath, ctx.socketPath, ctx.sessionName), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!paneSplitter->terminalMaximized(), 10000);

    delete attach.mw.data();
}

// Zooming from the tmux side (equivalent to the user pressing prefix+z) must
// also be reflected as a kmux splitter maximize. Symmetric to
// testCtrlShiftEBoundToTmuxZoom — both sides must agree after the toggle.
void TmuxIntegrationTest::testTmuxZoomReflectedAsKonsoleMaximize()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto layoutSpec = TmuxTestFixture::horizontal({TmuxTestFixture::pane(), TmuxTestFixture::pane()});
    TmuxTestFixture::applyKonsoleLayout(layoutSpec, attach.mw->viewManager());

    ViewSplitter *paneSplitter = findTwoPaneSplitter(attach.container);
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");
    QVERIFY(!paneSplitter->terminalMaximized());
    QVERIFY(!tmuxWindowZoomed(tmuxPath, ctx.socketPath, ctx.sessionName));

    // tmux-side zoom via `resize-pane -Z` (the non-control-mode equivalent of
    // the user pressing prefix+z in an interactive client).
    QProcess zoom;
    zoom.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("resize-pane"), QStringLiteral("-Z"), QStringLiteral("-t"), ctx.sessionName});
    QVERIFY(zoom.waitForFinished(5000));
    QCOMPARE(zoom.exitCode(), 0);

    QTRY_VERIFY_WITH_TIMEOUT(tmuxWindowZoomed(tmuxPath, ctx.socketPath, ctx.sessionName), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(paneSplitter->terminalMaximized(), 10000);

    // Unzoom on the tmux side.
    QProcess unzoom;
    unzoom.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("resize-pane"), QStringLiteral("-Z"), QStringLiteral("-t"), ctx.sessionName});
    QVERIFY(unzoom.waitForFinished(5000));
    QCOMPARE(unzoom.exitCode(), 0);

    QTRY_VERIFY_WITH_TIMEOUT(!tmuxWindowZoomed(tmuxPath, ctx.socketPath, ctx.sessionName), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!paneSplitter->terminalMaximized(), 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testBreakPane()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Setup 2-pane tmux session
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto layoutSpec = TmuxTestFixture::horizontal({TmuxTestFixture::pane(), TmuxTestFixture::pane()});
    TmuxTestFixture::applyKonsoleLayout(layoutSpec, attach.mw->viewManager());

    // Find the splitter with 2 displays
    ViewSplitter *paneSplitter = nullptr;
    for (int i = 0; i < attach.container->count(); ++i) {
        auto *splitter = attach.container->viewSplitterAt(i);
        if (splitter) {
            auto terminals = splitter->findChildren<TerminalDisplay *>();
            if (terminals.size() == 2) {
                paneSplitter = splitter;
                break;
            }
        }
    }
    QVERIFY2(paneSplitter, "Expected a ViewSplitter with 2 TerminalDisplay children");

    int initialTabCount = attach.mw->viewManager()->activeContainer()->count();

    // Find a pane session and its controller (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    int paneId = controller->paneIdForSession(paneSession);
    QVERIFY(paneId >= 0);

    // Break the pane out into a new tmux window
    controller->requestBreakPane(paneId);

    // Wait for tab count to increase (new tmux window → new tab)
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() == initialTabCount + 1;
        }(),
        10000);

    // Verify the controller now has 2 windows, each with 1 pane
    QCOMPARE(controller->windowCount(), 2);
    const auto &windowTabs = controller->windowToTabIndex();
    for (auto it = windowTabs.constBegin(); it != windowTabs.constEnd(); ++it) {
        QCOMPARE(controller->paneCountForWindow(it.key()), 1);
        auto *splitter = attach.container->viewSplitterAt(it.value());
        QVERIFY(splitter);
        auto terminals = splitter->findChildren<TerminalDisplay *>();
        QCOMPARE(terminals.size(), 1);
    }

    // Verify tmux confirms 2 windows exist
    QProcess listWindows;
    listWindows.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-windows"), QStringLiteral("-t"), ctx.sessionName});
    QVERIFY(listWindows.waitForFinished(5000));
    QString windowOutput = QString::fromUtf8(listWindows.readAllStandardOutput()).trimmed();
    int windowCount = windowOutput.split(QLatin1Char('\n'), Qt::SkipEmptyParts).size();
    QCOMPARE(windowCount, 2);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSplitPaneInheritsWorkingDirectory()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // cd to /tmp so we have a known directory
    QProcess sendCd;
    sendCd.start(tmuxPath,
                 {QStringLiteral("-S"),
                  ctx.socketPath,
                  QStringLiteral("send-keys"),
                  QStringLiteral("-t"),
                  ctx.sessionName,
                  QStringLiteral("cd /tmp"),
                  QStringLiteral("Enter")});
    QVERIFY(sendCd.waitForFinished(5000));
    QCOMPARE(sendCd.exitCode(), 0);
    QTest::qWait(500);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the pane session and its controller (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(paneSession);
    QVERIFY(controller);
    int paneId = controller->paneIdForSession(paneSession);
    QVERIFY(paneId >= 0);

    // Wait for the working directory to propagate to the VirtualSession
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QString dir = paneSession->currentWorkingDirectory();
        return dir.contains(QStringLiteral("tmp"));
    }(), 10000);

    // Request a horizontal split, passing the working directory
    controller->requestSplitPane(paneId, Qt::Horizontal, QStringLiteral("/tmp"));

    // Wait for the split to appear: a ViewSplitter with 2 TerminalDisplay children
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            if (!container)
                return false;
            for (int i = 0; i < container->count(); ++i) {
                auto *splitter = container->viewSplitterAt(i);
                if (splitter) {
                    auto terminals = splitter->findChildren<TerminalDisplay *>();
                    if (terminals.size() == 2) {
                        return true;
                    }
                }
            }
            return false;
        }(),
        10000);

    // Verify the new pane started in /tmp by querying tmux
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_current_path}")});
        check.waitForFinished(3000);
        QStringList paths = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        if (paths.size() != 2) return false;
        // Both the original pane and the new pane should be in /tmp
        return paths[0].contains(QStringLiteral("tmp")) && paths[1].contains(QStringLiteral("tmp"));
    }(), 10000);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testNewWindowInheritsWorkingDirectory()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // cd to /tmp so we have a known directory
    QProcess sendCd;
    sendCd.start(tmuxPath,
                 {QStringLiteral("-S"),
                  ctx.socketPath,
                  QStringLiteral("send-keys"),
                  QStringLiteral("-t"),
                  ctx.sessionName,
                  QStringLiteral("cd /tmp"),
                  QStringLiteral("Enter")});
    QVERIFY(sendCd.waitForFinished(5000));
    QCOMPARE(sendCd.exitCode(), 0);
    QTest::qWait(500);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);

    int initialTabCount = attach.mw->viewManager()->activeContainer()->count();

    // Request a new tmux window with /tmp as working directory
    controller->requestNewWindow(QStringLiteral("/tmp"));

    // Wait for the new tab to appear
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() == initialTabCount + 1;
        }(),
        10000);

    // Verify the new window's pane started in /tmp by querying tmux
    QTRY_VERIFY_WITH_TIMEOUT([&]() {
        QProcess check;
        check.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-a"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_current_path}")});
        check.waitForFinished(3000);
        QStringList paths = QString::fromUtf8(check.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        if (paths.size() != 2) return false;
        // The new window's pane should be in /tmp
        return paths[1].contains(QStringLiteral("tmp"));
    }(), 10000);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testOscColorQueryNotLeakedAsKeystrokes()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the pane session (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    // Spy on data sent back from the emulation (this becomes send-keys in tmux mode)
    QSignalSpy sendSpy(paneSession->emulation(), &Emulation::sendData);

    // Send an OSC 10 foreground color query into the pane from the tmux side.
    // This simulates what happens when a program like bat sends "\033]10;?\007"
    // — tmux forwards the pane output as %output to Konsole's emulation.
    QProcess sendQuery;
    sendQuery.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("send-keys"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-l"),
                     QStringLiteral("printf '\\033]10;?\\007'")});
    QVERIFY(sendQuery.waitForFinished(5000));
    QCOMPARE(sendQuery.exitCode(), 0);
    // Execute the printf command
    QProcess sendEnter;
    sendEnter.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("send-keys"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("Enter")});
    QVERIFY(sendEnter.waitForFinished(5000));
    QCOMPARE(sendEnter.exitCode(), 0);

    // Wait for the output to propagate through tmux %output → Konsole emulation
    QTest::qWait(3000);

    // Check if any response containing "rgb:" was sent back via sendData.
    // This is the bug: the OSC color response should NOT be sent back as
    // keystrokes to the tmux pane, because it will appear as visible text.
    bool leaked = false;
    for (const auto &call : sendSpy) {
        QByteArray data = call.at(0).toByteArray();
        if (data.contains("rgb:")) {
            leaked = true;
            break;
        }
    }
    QVERIFY2(!leaked, "OSC color query response was leaked back as keystrokes to tmux pane");

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testCyrillicInputPreservesUtf8()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the pane session (all sessions are pane sessions)
    Session *paneSession = nullptr;
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    paneSession = sessions.first();
    QVERIFY(paneSession);

    // TODO: adapt for TmuxProcessBridge — no emulation to spy on for the gateway.
    // With TmuxProcessBridge, tmux commands are sent via QProcess stdin, not
    // through a gateway Session's emulation. We verify the end-to-end result
    // by checking what tmux actually received instead.

    // Simulate typing Cyrillic text into the pane.
    // This goes through: sendText → Vt102Emulation → sendData signal →
    //   TmuxPaneManager lambda → TmuxGateway::sendKeys → QProcess stdin
    const QString cyrillicText = QStringLiteral("слоп");
    paneSession->emulation()->sendText(cyrillicText);

    // Let the event loop process and tmux receive the command
    QTest::qWait(1000);

    // Verify end-to-end: capture the tmux pane and check that the Cyrillic text
    // was received correctly (not garbled by hex encoding).
    QProcess capture;
    capture.start(tmuxPath,
                  {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("capture-pane"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-p")});
    QVERIFY(capture.waitForFinished(5000));
    QString paneContent = QString::fromUtf8(capture.readAllStandardOutput());

    // The pane should contain the Cyrillic text as-is (it appears on the command line)
    bool containsLiteralCyrillic = paneContent.contains(cyrillicText);

    // Also check for the broken hex encoding pattern appearing in the pane.
    // If broken, we'd see something like: 0xd1 0x81 0xd0 0xbb ...
    bool containsHexEncoded = paneContent.contains(QStringLiteral("0xd0"));

    QVERIFY2(containsLiteralCyrillic,
             qPrintable(QStringLiteral("Cyrillic text should be sent as literal UTF-8 via send-keys -l, "
                                       "but the pane contains: %1")
                            .arg(paneContent)));
    QVERIFY2(!containsHexEncoded,
             qPrintable(QStringLiteral("Cyrillic bytes should NOT be hex-encoded as individual bytes, "
                                       "but the pane contains: %1")
                            .arg(paneContent)));

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxAttachNoSessions()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // Use TmuxProcessBridge to attempt "tmux -C attach" when there are no
    // tmux sessions. The bridge should handle the immediate exit gracefully
    // without crashing or leaking commands.
    auto *mw = new MainWindow();
    QPointer<MainWindow> mwGuard(mw);
    ViewManager *vm = mw->viewManager();

    // Use a fresh socket so there is guaranteed no server running on it
    const QString socketPath = m_tmuxTmpDir.path() + QStringLiteral("/tmux-no-sessions");

    auto *bridge = new TmuxProcessBridge(vm, mw);
    QSignalSpy disconnectedSpy(bridge, &TmuxProcessBridge::disconnected);

    // Start with "attach" which should fail immediately (no sessions)
    bridge->start(tmuxPath, {QStringLiteral("-S"), socketPath}, {QStringLiteral("attach")});

    // Wait for the bridge to report disconnection (tmux exits with error)
    QTRY_VERIFY_WITH_TIMEOUT(disconnectedSpy.count() >= 1, 10000);

    // The ViewManager should have no sessions (no pane tabs created)
    QVERIFY2(vm->sessions().isEmpty(), "No pane sessions should be created when tmux attach fails");

    delete mwGuard.data();
}

void TmuxIntegrationTest::testAttachMultipleWindows()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a tmux session with 1 window, then add a second window via tmux command
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Create a second tmux window before attaching
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    // Attach Konsole
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for both tmux windows to appear as tabs
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() >= 2;
        }(),
        10000);

    auto *container = attach.mw->viewManager()->activeContainer();
    QCOMPARE(container->count(), 2);

    // Verify the controller sees 2 windows
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);
    QCOMPARE(controller->windowCount(), 2);

    // Each window should have 1 pane
    const auto &windowTabs = controller->windowToTabIndex();
    for (auto it = windowTabs.constBegin(); it != windowTabs.constEnd(); ++it) {
        QCOMPARE(controller->paneCountForWindow(it.key()), 1);
    }

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testNewWindowCreatesTab()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto *container = attach.mw->viewManager()->activeContainer();
    int initialTabCount = container->count();

    // Get the controller
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);

    // Request a new window via the controller
    controller->requestNewWindow(QString());

    // Wait for the new tab to appear
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() == initialTabCount + 1;
        }(),
        10000);

    QCOMPARE(controller->windowCount(), 2);

    // Verify tmux also has 2 windows
    QProcess listWindows;
    listWindows.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-windows"), QStringLiteral("-t"), ctx.sessionName});
    QVERIFY(listWindows.waitForFinished(5000));
    QString windowOutput = QString::fromUtf8(listWindows.readAllStandardOutput()).trimmed();
    int windowCount = windowOutput.split(QLatin1Char('\n'), Qt::SkipEmptyParts).size();
    QCOMPARE(windowCount, 2);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testBackgroundNewWindowFocusesNewTab()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);

    auto *originalSplitter = container->viewSplitterAt(container->currentIndex());
    QVERIFY(originalSplitter);
    auto *originalDisplay = originalSplitter->activeTerminalDisplay();
    QVERIFY(originalDisplay);
    const int originalPaneId = controller->paneIdForSession(originalDisplay->sessionController()->session());
    QVERIFY(originalPaneId >= 0);
    const int originalWindowId = controller->windowIdForPane(originalPaneId);
    QVERIFY(originalWindowId >= 0);

    originalDisplay->setFocus(Qt::OtherFocusReason);
    QTRY_COMPARE_WITH_TIMEOUT(QApplication::focusWidget(), static_cast<QWidget *>(originalDisplay), 5000);

    // Simulate a background process creating a detached tmux window. kmux
    // responds to %window-add by showing a new tab and synchronizing tmux's
    // active window with it. Keyboard focus must follow the visible tab.
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("new-window"),
                     QStringLiteral("-d"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("bash --norc --noprofile")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(controller->windowCount(), 2, 10000);

    int newTabIndex = -1;
    const auto &windowTabs = controller->windowToTabIndex();
    for (auto it = windowTabs.constBegin(); it != windowTabs.constEnd(); ++it) {
        if (it.key() != originalWindowId) {
            newTabIndex = it.value();
            break;
        }
    }
    QVERIFY(newTabIndex >= 0);

    // The visual switch already works in the buggy implementation.
    QTRY_COMPARE_WITH_TIMEOUT(container->currentIndex(), newTabIndex, 5000);
    auto *newSplitter = container->viewSplitterAt(newTabIndex);
    QVERIFY(newSplitter);
    auto *newDisplay = newSplitter->activeTerminalDisplay();
    QVERIFY(newDisplay);
    const int newPaneId = controller->paneIdForSession(newDisplay->sessionController()->session());
    QVERIFY(newPaneId >= 0);
    QVERIFY(newPaneId != originalPaneId);

    // Let the notification burst and queued focus events settle. The
    // regression leaves the new tab visible but asynchronously restores
    // keyboard focus to the original display.
    QTest::qWait(250);
    QCOMPARE(container->currentIndex(), newTabIndex);
    QVERIFY(newDisplay->isVisible());
    QVERIFY(!originalDisplay->isVisible());

    // Qt sends keyboard input to focusWidget(). If this remains
    // originalDisplay, typing in the visible new tab is delivered to the
    // hidden original pane.
    QVERIFY2(QApplication::focusWidget() != originalDisplay, "The new tab is visible, but keyboard focus remained on the hidden original pane");
    QCOMPARE(QApplication::focusWidget(), static_cast<QWidget *>(newDisplay));

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxWindowReorderMovesTabs()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    for (int i = 0; i < 2; ++i) {
        QProcess newWindow;
        newWindow.start(tmuxPath,
                        {QStringLiteral("-S"),
                         ctx.socketPath,
                         QStringLiteral("new-window"),
                         QStringLiteral("-d"),
                         QStringLiteral("-t"),
                         ctx.sessionName,
                         QStringLiteral("sleep 60")});
        QVERIFY(newWindow.waitForFinished(5000));
        QCOMPARE(newWindow.exitCode(), 0);
    }

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 3, 10000);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);

    const QList<int> initialOrder = tmuxWindowOrder(tmuxPath, ctx);
    QCOMPARE(initialOrder.size(), 3);
    QTRY_COMPARE_WITH_TIMEOUT(kmuxWindowOrder(controller), initialOrder, 10000);

    // Keep the middle window active while the two surrounding windows move.
    // This isolates tab reordering from tmux's active-window semantics.
    controller->requestSelectWindow(initialOrder.at(1));
    QTRY_COMPARE_WITH_TIMEOUT(container->currentIndex(), controller->windowToTabIndex().value(initialOrder.at(1)), 5000);
    QWidget *activePage = container->currentWidget();
    QVERIFY(activePage);

    // Reorder from a separate tmux client. swap-window emits no dedicated
    // control-mode notification, so kmux must learn the new indexes through
    // its all-window format subscription.
    QProcess swap;
    swap.start(tmuxPath,
               {QStringLiteral("-S"),
                ctx.socketPath,
                QStringLiteral("swap-window"),
                QStringLiteral("-s"),
                QStringLiteral("@%1").arg(initialOrder.first()),
                QStringLiteral("-t"),
                QStringLiteral("@%1").arg(initialOrder.last())});
    QVERIFY(swap.waitForFinished(5000));
    QCOMPARE(swap.exitCode(), 0);

    const QList<int> expectedOrder = tmuxWindowOrder(tmuxPath, ctx);
    QCOMPARE(expectedOrder.size(), 3);
    QVERIFY(expectedOrder != initialOrder);
    QTRY_COMPARE_WITH_TIMEOUT(kmuxWindowOrder(controller), expectedOrder, 10000);
    QCOMPARE(container->currentWidget(), activePage);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxInsertedWindowUsesIndexOrder()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    QProcess secondWindow;
    secondWindow.start(tmuxPath,
                       {QStringLiteral("-S"),
                        ctx.socketPath,
                        QStringLiteral("new-window"),
                        QStringLiteral("-d"),
                        QStringLiteral("-t"),
                        ctx.sessionName,
                        QStringLiteral("sleep 60")});
    QVERIFY(secondWindow.waitForFinished(5000));
    QCOMPARE(secondWindow.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);

    const QList<int> initialOrder = tmuxWindowOrder(tmuxPath, ctx);
    QCOMPARE(initialOrder.size(), 2);
    QTRY_COMPARE_WITH_TIMEOUT(kmuxWindowOrder(controller), initialOrder, 10000);

    // Insert before the first tmux index after kmux is already attached.
    // The old implementation appended every %window-add as the last tab.
    QProcess insertedWindow;
    insertedWindow.start(tmuxPath,
                         {QStringLiteral("-S"),
                          ctx.socketPath,
                          QStringLiteral("new-window"),
                          QStringLiteral("-d"),
                          QStringLiteral("-b"),
                          QStringLiteral("-t"),
                          QStringLiteral("@%1").arg(initialOrder.first()),
                          QStringLiteral("-P"),
                          QStringLiteral("-F"),
                          QStringLiteral("#{window_id}"),
                          QStringLiteral("sleep 60")});
    QVERIFY(insertedWindow.waitForFinished(5000));
    QCOMPARE(insertedWindow.exitCode(), 0);
    const QString newWindowId = QString::fromUtf8(insertedWindow.readAllStandardOutput()).trimmed();
    QVERIFY(newWindowId.startsWith(QLatin1Char('@')));

    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 3, 10000);
    const QList<int> expectedOrder = tmuxWindowOrder(tmuxPath, ctx);
    QCOMPARE(expectedOrder.size(), 3);
    QCOMPARE(expectedOrder.first(), newWindowId.mid(1).toInt());
    QTRY_COMPARE_WITH_TIMEOUT(kmuxWindowOrder(controller), expectedOrder, 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTabReorderMovesTmuxWindows()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    for (int i = 0; i < 2; ++i) {
        QProcess newWindow;
        newWindow.start(tmuxPath,
                        {QStringLiteral("-S"),
                         ctx.socketPath,
                         QStringLiteral("new-window"),
                         QStringLiteral("-d"),
                         QStringLiteral("-t"),
                         ctx.sessionName,
                         QStringLiteral("sleep 60")});
        QVERIFY(newWindow.waitForFinished(5000));
        QCOMPARE(newWindow.exitCode(), 0);
    }

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 3, 10000);

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);

    const QList<int> initialOrder = tmuxWindowOrder(tmuxPath, ctx);
    QCOMPARE(initialOrder.size(), 3);
    QTRY_COMPARE_WITH_TIMEOUT(kmuxWindowOrder(controller), initialOrder, 10000);

    container->setCurrentIndex(controller->windowToTabIndex().value(initialOrder.first()), Qt::OtherFocusReason);
    controller->requestSelectWindow(initialOrder.first());
    QTRY_COMPARE_WITH_TIMEOUT(container->currentIndex(), controller->windowToTabIndex().value(initialOrder.first()), 5000);
    QWidget *activePage = container->currentWidget();
    QVERIFY(activePage);

    // This is the same QTabBar operation used by drag reordering and the
    // Move Tab Left/Right actions. The visual move should be persisted to
    // tmux rather than snapping back on the next index notification, and the
    // selected page must stay selected while its tmux index changes.
    container->tabBar()->moveTab(0, 1);
    QList<int> desiredOrder = initialOrder;
    desiredOrder.move(0, 1);
    QCOMPARE(kmuxWindowOrder(controller), desiredOrder);

    QTRY_COMPARE_WITH_TIMEOUT(tmuxWindowOrder(tmuxPath, ctx), desiredOrder, 10000);
    QTest::qWait(1200); // let the subscription echo and reconciliation settle
    QCOMPARE(kmuxWindowOrder(controller), desiredOrder);
    QCOMPARE(container->currentWidget(), activePage);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testCloseWindowFromTmuxRemovesTab()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a session, then add a second window
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Add a second window
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    // Attach
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for 2 tabs
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() >= 2;
        }(),
        10000);

    auto *container = attach.mw->viewManager()->activeContainer();
    QCOMPARE(container->count(), 2);

    // Kill the second tmux window from outside
    QProcess killWindow;
    killWindow.start(tmuxPath,
                     {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-window"), QStringLiteral("-t"), QStringLiteral("%1:1").arg(ctx.sessionName)});
    QVERIFY(killWindow.waitForFinished(5000));
    QCOMPARE(killWindow.exitCode(), 0);

    // Wait for the tab to be removed
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() == 1;
        }(),
        10000);

    // Verify the controller sees 1 window
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);
    QCOMPARE(controller->windowCount(), 1);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testCloseWindowTabFromKonsole()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a session with 1 window, then add a second
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Add a second window
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    // Attach
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for 2 tabs
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() >= 2;
        }(),
        10000);

    auto *container = attach.mw->viewManager()->activeContainer();
    QCOMPARE(container->count(), 2);

    // Find a pane session from the second window and close it
    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(sessions.size() >= 2);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);

    // Find a session that belongs to a different window than the first session
    int firstPaneId = controller->paneIdForSession(sessions.first());
    int firstWindowId = controller->windowIdForPane(firstPaneId);
    Session *secondWindowSession = nullptr;
    for (Session *s : sessions) {
        int paneId = controller->paneIdForSession(s);
        if (paneId >= 0 && controller->windowIdForPane(paneId) != firstWindowId) {
            secondWindowSession = s;
            break;
        }
    }
    QVERIFY2(secondWindowSession, "Should find a session belonging to the second window");

    // Close the second window's pane session from Konsole.
    // This exercises the fix: VirtualSession::closeInNormalWay() should
    // send kill-pane to tmux, which destroys the window (single-pane window).
    secondWindowSession->closeInNormalWay();

    // Wait for the tab to be removed
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() == 1;
        }(),
        10000);

    // Verify tmux also has only 1 window
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            QProcess listWindows;
            listWindows.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-windows"), QStringLiteral("-t"), ctx.sessionName});
            listWindows.waitForFinished(3000);
            QString windowOutput = QString::fromUtf8(listWindows.readAllStandardOutput()).trimmed();
            int windowCount = windowOutput.split(QLatin1Char('\n'), Qt::SkipEmptyParts).size();
            return windowCount == 1;
        }(),
        10000);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testRenameWindowFromTmuxUpdatesTab()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container->count() >= 1);

    // Snapshot the tab text before the rename. Tab text is now driven by
    // the Konsole title format pipeline (which doesn't include the tmux
    // window name), so we don't expect the rename to change tab text on
    // its own. What we do verify is that the rename signal flows cleanly
    // through onWindowRenamed → queryPaneTitleInfo without crashing or
    // breaking the tab.
    auto *containerBefore = attach.mw->viewManager()->activeContainer();
    QVERIFY(containerBefore->count() >= 1);
    const QString tabTextBefore = containerBefore->tabText(0);

    QProcess renameWindow;
    renameWindow.start(tmuxPath,
                       {QStringLiteral("-S"),
                        ctx.socketPath,
                        QStringLiteral("rename-window"),
                        QStringLiteral("-t"),
                        QStringLiteral("%1:0").arg(ctx.sessionName),
                        QStringLiteral("my-custom-name")});
    QVERIFY(renameWindow.waitForFinished(5000));
    QCOMPARE(renameWindow.exitCode(), 0);

    // Confirm via tmux directly that the rename took effect.
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            QProcess listProc;
            listProc.start(tmuxPath,
                           {QStringLiteral("-S"),
                            ctx.socketPath,
                            QStringLiteral("display-message"),
                            QStringLiteral("-p"),
                            QStringLiteral("-t"),
                            QStringLiteral("%1:0").arg(ctx.sessionName),
                            QStringLiteral("#{window_name}")});
            if (!listProc.waitForFinished(2000)) {
                return false;
            }
            const QString out = QString::fromUtf8(listProc.readAllStandardOutput()).trimmed();
            return out == QStringLiteral("my-custom-name");
        }(),
        5000);

    // The tab still exists, has non-empty (format-driven) text, and the
    // window-id mapping survived the rename.
    auto *containerAfter = attach.mw->viewManager()->activeContainer();
    QCOMPARE(containerAfter->count(), containerBefore->count());
    QVERIFY(!containerAfter->tabText(0).isEmpty());
    Q_UNUSED(tabTextBefore);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSwapPaneFromTmux()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a 2-pane horizontal split
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the splitter with 2 displays
    auto *container = attach.mw->viewManager()->activeContainer();
    ViewSplitter *paneSplitter = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            for (int i = 0; i < container->count(); ++i) {
                auto *splitter = container->viewSplitterAt(i);
                if (splitter && splitter->findChildren<TerminalDisplay *>().size() == 2) {
                    paneSplitter = splitter;
                    return true;
                }
            }
            return false;
        }(),
        10000);

    // Record which pane is on the left and which is on the right
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    auto *leftDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(0));
    auto *rightDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(1));
    QVERIFY(leftDisplay);
    QVERIFY(rightDisplay);

    int leftPaneId = controller->paneIdForSession(leftDisplay->sessionController()->session());
    int rightPaneId = controller->paneIdForSession(rightDisplay->sessionController()->session());
    QVERIFY(leftPaneId >= 0);
    QVERIFY(rightPaneId >= 0);
    QVERIFY(leftPaneId != rightPaneId);

    // Swap panes from tmux
    QProcess swapPane;
    swapPane.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("swap-pane"),
                    QStringLiteral("-s"),
                    QLatin1Char('%') + QString::number(leftPaneId),
                    QStringLiteral("-t"),
                    QLatin1Char('%') + QString::number(rightPaneId)});
    QVERIFY(swapPane.waitForFinished(5000));
    QCOMPARE(swapPane.exitCode(), 0);

    // Wait for the layout change to be applied — the pane IDs should swap positions
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            // Re-find the splitter (it may have been rebuilt)
            paneSplitter = nullptr;
            for (int i = 0; i < container->count(); ++i) {
                auto *splitter = container->viewSplitterAt(i);
                if (splitter && splitter->findChildren<TerminalDisplay *>().size() == 2) {
                    paneSplitter = splitter;
                    break;
                }
            }
            if (!paneSplitter)
                return false;
            auto *newLeft = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(0));
            auto *newRight = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(1));
            if (!newLeft || !newRight)
                return false;
            int newLeftPaneId = controller->paneIdForSession(newLeft->sessionController()->session());
            int newRightPaneId = controller->paneIdForSession(newRight->sessionController()->session());
            // After swap: the originally-left pane should now be on the right and vice versa
            return newLeftPaneId == rightPaneId && newRightPaneId == leftPaneId;
        }(),
        10000);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSwapPaneFromKonsole()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a 2-pane horizontal split
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Find the splitter with 2 displays
    auto *container = attach.mw->viewManager()->activeContainer();
    ViewSplitter *paneSplitter = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            for (int i = 0; i < container->count(); ++i) {
                auto *splitter = container->viewSplitterAt(i);
                if (splitter && splitter->findChildren<TerminalDisplay *>().size() == 2) {
                    paneSplitter = splitter;
                    return true;
                }
            }
            return false;
        }(),
        10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    auto *leftDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(0));
    auto *rightDisplay = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(1));
    QVERIFY(leftDisplay);
    QVERIFY(rightDisplay);

    int leftPaneId = controller->paneIdForSession(leftDisplay->sessionController()->session());
    int rightPaneId = controller->paneIdForSession(rightDisplay->sessionController()->session());
    QVERIFY(leftPaneId >= 0);
    QVERIFY(rightPaneId >= 0);
    QVERIFY(leftPaneId != rightPaneId);

    // Swap panes from Konsole
    controller->requestSwapPane(leftPaneId, rightPaneId);

    // Wait for the layout change — pane positions should swap
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            paneSplitter = nullptr;
            for (int i = 0; i < container->count(); ++i) {
                auto *splitter = container->viewSplitterAt(i);
                if (splitter && splitter->findChildren<TerminalDisplay *>().size() == 2) {
                    paneSplitter = splitter;
                    break;
                }
            }
            if (!paneSplitter)
                return false;
            auto *newLeft = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(0));
            auto *newRight = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(1));
            if (!newLeft || !newRight)
                return false;
            int newLeftPaneId = controller->paneIdForSession(newLeft->sessionController()->session());
            int newRightPaneId = controller->paneIdForSession(newRight->sessionController()->session());
            return newLeftPaneId == rightPaneId && newRightPaneId == leftPaneId;
        }(),
        10000);

    // Verify tmux also reflects the swap
    QProcess listPanes;
    listPanes.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_id}")});
    QVERIFY(listPanes.waitForFinished(5000));
    QCOMPARE(listPanes.exitCode(), 0);
    QStringList paneOrder = QString::fromUtf8(listPanes.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QCOMPARE(paneOrder.size(), 2);
    // After swap: first pane in tmux list should be the originally-right pane
    QCOMPARE(paneOrder[0], QLatin1Char('%') + QString::number(rightPaneId));
    QCOMPARE(paneOrder[1], QLatin1Char('%') + QString::number(leftPaneId));

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testMovePaneFromTmux()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a session with 2 windows, each with 1 pane
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Add a second window
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for 2 tabs
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() >= 2;
        }(),
        10000);

    auto *container = attach.mw->viewManager()->activeContainer();
    QCOMPARE(container->count(), 2);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QCOMPARE(controller->windowCount(), 2);

    // Get pane IDs from each window
    const auto &windowTabs = controller->windowToTabIndex();
    QList<int> windowIds = windowTabs.keys();
    QCOMPARE(windowIds.size(), 2);

    // Get the pane ID from window 1 (the second window)
    int window1PaneId = -1;
    {
        int tabIndex = windowTabs.value(windowIds[1]);
        auto *splitter = container->viewSplitterAt(tabIndex);
        QVERIFY(splitter);
        auto terminals = splitter->findChildren<TerminalDisplay *>();
        QCOMPARE(terminals.size(), 1);
        window1PaneId = controller->paneIdForSession(terminals.first()->sessionController()->session());
        QVERIFY(window1PaneId >= 0);
    }

    // Get the pane ID from window 0
    int window0PaneId = -1;
    {
        int tabIndex = windowTabs.value(windowIds[0]);
        auto *splitter = container->viewSplitterAt(tabIndex);
        QVERIFY(splitter);
        auto terminals = splitter->findChildren<TerminalDisplay *>();
        QCOMPARE(terminals.size(), 1);
        window0PaneId = controller->paneIdForSession(terminals.first()->sessionController()->session());
        QVERIFY(window0PaneId >= 0);
    }

    // Move pane from window 1 into window 0 (horizontal split) via tmux
    QProcess movePane;
    movePane.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("move-pane"),
                    QStringLiteral("-h"),
                    QStringLiteral("-s"),
                    QLatin1Char('%') + QString::number(window1PaneId),
                    QStringLiteral("-t"),
                    QLatin1Char('%') + QString::number(window0PaneId)});
    QVERIFY(movePane.waitForFinished(5000));
    QCOMPARE(movePane.exitCode(), 0);

    // Window 1 should disappear (it had only 1 pane), leaving 1 tab with 2 panes
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            if (!c || c->count() != 1)
                return false;
            auto *splitter = c->viewSplitterAt(0);
            return splitter && splitter->findChildren<TerminalDisplay *>().size() == 2;
        }(),
        10000);

    QCOMPARE(controller->windowCount(), 1);

    // Cleanup
    delete attach.mw.data();
}

void TmuxIntegrationTest::testMovePaneFromKonsole()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a session with 2 windows, each with 1 pane
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Add a second window
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for 2 tabs
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            return c && c->count() >= 2;
        }(),
        10000);

    auto *container = attach.mw->viewManager()->activeContainer();
    QCOMPARE(container->count(), 2);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QCOMPARE(controller->windowCount(), 2);

    // Get pane IDs from each window
    const auto &windowTabs = controller->windowToTabIndex();
    QList<int> windowIds = windowTabs.keys();
    QCOMPARE(windowIds.size(), 2);

    int window0PaneId = -1;
    int window1PaneId = -1;
    {
        auto *splitter0 = container->viewSplitterAt(windowTabs.value(windowIds[0]));
        auto *splitter1 = container->viewSplitterAt(windowTabs.value(windowIds[1]));
        QVERIFY(splitter0);
        QVERIFY(splitter1);
        window0PaneId = controller->paneIdForSession(splitter0->findChildren<TerminalDisplay *>().first()->sessionController()->session());
        window1PaneId = controller->paneIdForSession(splitter1->findChildren<TerminalDisplay *>().first()->sessionController()->session());
        QVERIFY(window0PaneId >= 0);
        QVERIFY(window1PaneId >= 0);
    }

    // Move pane from window 1 into window 0 via Konsole
    controller->requestMovePane(window1PaneId, window0PaneId, Qt::Horizontal, false);

    // Window 1 should disappear, leaving 1 tab with 2 panes
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            if (!c || c->count() != 1)
                return false;
            auto *splitter = c->viewSplitterAt(0);
            return splitter && splitter->findChildren<TerminalDisplay *>().size() == 2;
        }(),
        10000);

    QCOMPARE(controller->windowCount(), 1);

    // Verify tmux also has 1 window with 2 panes
    QProcess listPanes;
    listPanes.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_id}")});
    QVERIFY(listPanes.waitForFinished(5000));
    QCOMPARE(listPanes.exitCode(), 0);
    QStringList paneLines = QString::fromUtf8(listPanes.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QCOMPARE(paneLines.size(), 2);

    // Cleanup
    delete attach.mw.data();
}

void TmuxIntegrationTest::testMovePaneFromTwoToOneFromTmux()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a 2-pane window + a 1-pane window
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Add a second window with 1 pane
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for 2 tabs
    auto *container = attach.mw->viewManager()->activeContainer();
    QTRY_VERIFY_WITH_TIMEOUT(container && container->count() >= 2, 10000);
    QCOMPARE(container->count(), 2);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    // Find the 2-pane window and the 1-pane window
    const auto &windowTabs = controller->windowToTabIndex();
    int twoPaneWindowId = -1;
    int onePaneWindowId = -1;
    int movePaneId = -1; // pane to move from the 2-pane window
    int targetPaneId = -1; // pane in the 1-pane window
    for (auto it = windowTabs.constBegin(); it != windowTabs.constEnd(); ++it) {
        if (controller->paneCountForWindow(it.key()) == 2) {
            twoPaneWindowId = it.key();
        } else if (controller->paneCountForWindow(it.key()) == 1) {
            onePaneWindowId = it.key();
        }
    }
    QVERIFY(twoPaneWindowId >= 0);
    QVERIFY(onePaneWindowId >= 0);

    // Get a pane ID from the 2-pane window (the right one)
    {
        auto *splitter = container->viewSplitterAt(windowTabs.value(twoPaneWindowId));
        auto terminals = splitter->findChildren<TerminalDisplay *>();
        QCOMPARE(terminals.size(), 2);
        movePaneId = controller->paneIdForSession(terminals.last()->sessionController()->session());
    }
    // Get the pane ID from the 1-pane window
    {
        auto *splitter = container->viewSplitterAt(windowTabs.value(onePaneWindowId));
        auto terminals = splitter->findChildren<TerminalDisplay *>();
        QCOMPARE(terminals.size(), 1);
        targetPaneId = controller->paneIdForSession(terminals.first()->sessionController()->session());
    }
    QVERIFY(movePaneId >= 0);
    QVERIFY(targetPaneId >= 0);

    // Move one pane from the 2-pane window to the 1-pane window via tmux
    QProcess movePane;
    movePane.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("move-pane"),
                    QStringLiteral("-h"),
                    QStringLiteral("-s"),
                    QLatin1Char('%') + QString::number(movePaneId),
                    QStringLiteral("-t"),
                    QLatin1Char('%') + QString::number(targetPaneId)});
    QVERIFY(movePane.waitForFinished(5000));
    QCOMPARE(movePane.exitCode(), 0);

    // Both windows should now have 1 and 2 panes (moved from first to second)
    // Still 2 tabs, but the pane counts should have changed
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            return controller->paneCountForWindow(twoPaneWindowId) == 1 && controller->paneCountForWindow(onePaneWindowId) == 2;
        }(),
        10000);

    // Verify Konsole splitter tree matches
    {
        auto *splitter1 = container->viewSplitterAt(windowTabs.value(twoPaneWindowId));
        auto *splitter2 = container->viewSplitterAt(windowTabs.value(onePaneWindowId));
        QVERIFY(splitter1);
        QVERIFY(splitter2);
        QCOMPARE(splitter1->findChildren<TerminalDisplay *>().size(), 1);
        QCOMPARE(splitter2->findChildren<TerminalDisplay *>().size(), 2);
    }

    // Cleanup
    delete attach.mw.data();
}

void TmuxIntegrationTest::testMovePaneFromTwoToOneFromKonsole()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Create a 2-pane window + a 1-pane window
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Add a second window with 1 pane
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Wait for 2 tabs
    auto *container = attach.mw->viewManager()->activeContainer();
    QTRY_VERIFY_WITH_TIMEOUT(container && container->count() >= 2, 10000);
    QCOMPARE(container->count(), 2);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    const auto &windowTabs = controller->windowToTabIndex();
    int twoPaneWindowId = -1;
    int onePaneWindowId = -1;
    int movePaneId = -1;
    int targetPaneId = -1;
    for (auto it = windowTabs.constBegin(); it != windowTabs.constEnd(); ++it) {
        if (controller->paneCountForWindow(it.key()) == 2) {
            twoPaneWindowId = it.key();
        } else if (controller->paneCountForWindow(it.key()) == 1) {
            onePaneWindowId = it.key();
        }
    }
    QVERIFY(twoPaneWindowId >= 0);
    QVERIFY(onePaneWindowId >= 0);

    {
        auto *splitter = container->viewSplitterAt(windowTabs.value(twoPaneWindowId));
        auto terminals = splitter->findChildren<TerminalDisplay *>();
        QCOMPARE(terminals.size(), 2);
        movePaneId = controller->paneIdForSession(terminals.last()->sessionController()->session());
    }
    {
        auto *splitter = container->viewSplitterAt(windowTabs.value(onePaneWindowId));
        auto terminals = splitter->findChildren<TerminalDisplay *>();
        QCOMPARE(terminals.size(), 1);
        targetPaneId = controller->paneIdForSession(terminals.first()->sessionController()->session());
    }
    QVERIFY(movePaneId >= 0);
    QVERIFY(targetPaneId >= 0);

    // Move pane from 2-pane window to 1-pane window via Konsole
    controller->requestMovePane(movePaneId, targetPaneId, Qt::Horizontal, false);

    // Pane counts should change: 2→1, 1→2
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            return controller->paneCountForWindow(twoPaneWindowId) == 1 && controller->paneCountForWindow(onePaneWindowId) == 2;
        }(),
        10000);

    // Verify splitter trees
    {
        auto *splitter1 = container->viewSplitterAt(windowTabs.value(twoPaneWindowId));
        auto *splitter2 = container->viewSplitterAt(windowTabs.value(onePaneWindowId));
        QVERIFY(splitter1);
        QVERIFY(splitter2);
        QCOMPARE(splitter1->findChildren<TerminalDisplay *>().size(), 1);
        QCOMPARE(splitter2->findChildren<TerminalDisplay *>().size(), 2);
    }

    // Verify tmux agrees
    QProcess listWindows;
    listWindows.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctx.socketPath,
                       QStringLiteral("list-panes"),
                       QStringLiteral("-a"),
                       QStringLiteral("-t"),
                       ctx.sessionName,
                       QStringLiteral("-F"),
                       QStringLiteral("#{window_id} #{pane_id}")});
    QVERIFY(listWindows.waitForFinished(5000));
    QCOMPARE(listWindows.exitCode(), 0);
    QStringList lines = QString::fromUtf8(listWindows.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QCOMPARE(lines.size(), 3); // 3 total panes across 2 windows

    // Cleanup
    delete attach.mw.data();
}

void TmuxIntegrationTest::testNewTabFromTmuxPaneRespectsConfiguredPlacement_data()
{
    QTest::addColumn<int>("behavior");
    QTest::addColumn<int>("expectedNewTabIndex");

    QTest::newRow("at-end") << static_cast<int>(TabbedViewContainer::PutNewTabAtTheEnd) << 3;
    QTest::newRow("after-current") << static_cast<int>(TabbedViewContainer::PutNewTabAfterCurrentTab) << 2;
}

void TmuxIntegrationTest::testNewTabFromTmuxPaneRespectsConfiguredPlacement()
{
    QFETCH(int, behavior);
    QFETCH(int, expectedNewTabIndex);

    // Leave a gap in tmux's numeric window indexes. A plain `new-window`
    // reuses that gap, but the corresponding tab must still obey Konsole's
    // configured placement instead of jumping earlier in the tab bar.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    for (const int windowIndex : {2, 3}) {
        QProcess newWindow;
        newWindow.start(tmuxPath,
                        {QStringLiteral("-S"),
                         ctx.socketPath,
                         QStringLiteral("new-window"),
                         QStringLiteral("-d"),
                         QStringLiteral("-t"),
                         QStringLiteral("%1:%2").arg(ctx.sessionName).arg(windowIndex),
                         QStringLiteral("sleep 60")});
        QVERIFY(newWindow.waitForFinished(5000));
        QCOMPARE(newWindow.exitCode(), 0);
    }

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 3, 10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    const QList<int> initialOrder = tmuxWindowOrder(tmuxPath, ctx);
    QCOMPARE(initialOrder.size(), 3);
    QTRY_COMPARE_WITH_TIMEOUT(kmuxWindowOrder(controller), initialOrder, 10000);

    controller->requestSelectWindow(initialOrder.at(1));
    QTRY_COMPARE_WITH_TIMEOUT(container->currentIndex(), controller->windowToTabIndex().value(initialOrder.at(1)), 5000);
    const int initialCurrentIndex = container->currentIndex();
    QCOMPARE(initialCurrentIndex, 1);

    const int previousBehavior = KonsoleSettings::newTabBehavior();
    auto restoreBehavior = qScopeGuard([previousBehavior] {
        KonsoleSettings::setNewTabBehavior(previousBehavior);
    });
    KonsoleSettings::setNewTabBehavior(behavior);
    container->setNavigationBehavior(behavior);
    auto *currentSplitter = container->viewSplitterAt(initialCurrentIndex);
    QVERIFY(currentSplitter);
    auto *currentDisplay = currentSplitter->activeTerminalDisplay();
    QVERIFY(currentDisplay);
    currentDisplay->setFocus(Qt::OtherFocusReason);
    QTRY_COMPARE_WITH_TIMEOUT(QApplication::focusWidget(), static_cast<QWidget *>(currentDisplay), 5000);

    // Exercise the real shortcut rather than calling MainWindow::newTab().
    QAction *newTabAction = attach.mw->actionCollection()->action(QStringLiteral("new-tab"));
    QVERIFY2(newTabAction, "new-tab action not found");
    QTest::keyClick(currentDisplay, Qt::Key_T, Qt::ControlModifier | Qt::ShiftModifier);

    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 4, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(controller->windowCount(), 4, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(kmuxWindowOrder(controller), tmuxWindowOrder(tmuxPath, ctx), 10000);

    int newWindowId = -1;
    for (const int windowId : kmuxWindowOrder(controller)) {
        if (!initialOrder.contains(windowId)) {
            QCOMPARE(newWindowId, -1);
            newWindowId = windowId;
        }
    }
    QVERIFY(newWindowId >= 0);

    const int newTabIndex = controller->windowToTabIndex().value(newWindowId, -1);
    QVERIFY2(newTabIndex == expectedNewTabIndex,
             qPrintable(QStringLiteral("Ctrl+Shift+T put the new tab at index %1; preference requires index %2").arg(newTabIndex).arg(expectedNewTabIndex)));

    delete attach.mw.data();
}

namespace
{
QSharedPointer<QCommandLineParser> makeTestAppParser()
{
    auto parser = QSharedPointer<QCommandLineParser>::create();
    Application::populateCommandLineParser(parser.data());
    parser->process(QStringList{QStringLiteral("kmux")});
    return parser;
}

// Attach a tmux bridge to a fresh Application-owned MainWindow, so the new
// MainWindow is wired up with plugin registration and newTmuxWindowRequest
// routing. Mirrors TmuxTestFixture::attachKonsole but goes through Application.
void attachKonsoleViaApp(Application &app, const QString &tmuxPath, const TmuxTestFixture::SessionContext &ctx, TmuxTestFixture::AttachResult &result)
{
    MainWindow *mw = app.newMainWindow();
    result.mw = mw;
    auto *bridge = new TmuxProcessBridge(mw->viewManager(), mw);
    result.bridge = bridge;
    bool started = bridge->start(tmuxPath,
                                 {QStringLiteral("-S"), ctx.socketPath},
                                 {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), ctx.sessionName});
    QVERIFY(started);
    result.container = mw->viewManager()->activeContainer();
    QVERIFY(result.container);
    QTRY_VERIFY_WITH_TIMEOUT(result.container && result.container->count() >= 1, 10000);
}

QPointer<MainWindow> findOtherMainWindow(MainWindow *excluded)
{
    QPointer<MainWindow> found;
    const auto widgets = QApplication::topLevelWidgets();
    for (QWidget *w : widgets) {
        if (auto *mw = qobject_cast<MainWindow *>(w)) {
            if (mw != excluded) {
                found = mw;
                break;
            }
        }
    }
    return found;
}
} // namespace

void TmuxIntegrationTest::testNewMainWindowFromTmuxPane()
{
    // When the user invokes New Window (Ctrl+Shift+N) while focused on a tmux
    // pane, a new tmux window should be created AND a new kmux MainWindow should
    // open attached to that new tmux window.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Intentionally leaked — ~Application() calls SessionManager::closeAllSessions(),
    // which flips a persistent flag that poisons other tests. Process teardown
    // handles cleanup at the end.
    auto *app = new Application(makeTestAppParser(), {});

    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QCOMPARE(controller->windowCount(), 1);

    Session *origSession = attach.mw->viewManager()->sessions().first();
    int origPaneId = controller->paneIdForSession(origSession);
    QVERIFY(origPaneId >= 0);
    int origWindowId = controller->windowIdForPane(origPaneId);
    QVERIFY(origWindowId >= 0);

    // Trigger the New Window action (Ctrl+Shift+N)
    QAction *newWindowAction = attach.mw->actionCollection()->action(QStringLiteral("new-window"));
    QVERIFY2(newWindowAction, "new-window action not found");
    newWindowAction->trigger();

    // tmux should gain a second window. Query tmux directly — the source
    // controller hides the new window on its side (it goes to the new kmux
    // window instead), so controller->windowCount() stays at 1 here.
    auto countTmuxWindows = [&]() {
        QProcess listWindows;
        listWindows.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-windows"), QStringLiteral("-t"), ctx.sessionName});
        if (!listWindows.waitForFinished(5000)) {
            return -1;
        }
        const QString out = QString::fromUtf8(listWindows.readAllStandardOutput()).trimmed();
        return out.isEmpty() ? 0 : int(out.split(QLatin1Char('\n'), Qt::SkipEmptyParts).size());
    };
    QTRY_COMPARE_WITH_TIMEOUT(countTmuxWindows(), 2, 10000);

    // A second kmux MainWindow should appear
    QPointer<MainWindow> newMw;
    QTRY_VERIFY_WITH_TIMEOUT((newMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QVERIFY(newMw);

    // The new MainWindow should be attached to the newly created tmux window —
    // not a fresh local session, and not the original tmux window.
    QTRY_VERIFY_WITH_TIMEOUT(!newMw->viewManager()->sessions().isEmpty(), 10000);
    auto *newMwController = TmuxControllerRegistry::instance()->controllerForSession(newMw->viewManager()->sessions().first());
    QVERIFY2(newMwController, "New MainWindow's session is not attached to any tmux controller");
    QTRY_VERIFY_WITH_TIMEOUT(newMwController->activePaneId() >= 0, 10000);
    int newMwActiveWindowId = newMwController->windowIdForPane(newMwController->activePaneId());
    QVERIFY(newMwActiveWindowId >= 0);
    QVERIFY2(newMwActiveWindowId != origWindowId, "New kmux MainWindow's active tab is the original tmux window, not the new one");

    delete newMw.data();
    delete attach.mw.data();
}

namespace
{
// Fake plugin that records which MainWindows it's been registered on.
struct TestPlugin : public IKonsolePlugin {
    TestPlugin()
        : IKonsolePlugin(nullptr, {})
    {
    }
    void createWidgetsForMainWindow(MainWindow *mw) override
    {
        windowsCreated.append(mw);
    }
    void activeViewChanged(SessionController *, MainWindow *) override
    {
    }
    QList<MainWindow *> windowsCreated;
};
} // namespace

void TmuxIntegrationTest::testNewMainWindowFromTmuxPaneRegistersPlugins()
{
    // When Ctrl+Shift+N spawns a new tmux-attached MainWindow, the new window
    // should be created via Application::newMainWindow() so PluginManager
    // registers plugins on it (menus, widgets, activeViewChanged hooks). We
    // inject a test plugin into PluginManager, trigger the shortcut, and check
    // that the plugin's createWidgetsForMainWindow is called for the new window.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Intentionally leaked — see note in testNewMainWindowFromTmuxPane.
    auto *app = new Application(makeTestAppParser(), {});

    // Inject test plugin BEFORE creating any MainWindow so it's picked up on
    // every newMainWindow() call. Ownership transfers to PluginManager.
    auto *plugin = new TestPlugin;
    app->pluginManager()->addPlugin(plugin);

    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);

    // Application::newMainWindow → PluginManager::registerMainWindow already
    // called the plugin on the initial window.
    QCOMPARE(plugin->windowsCreated.size(), 1);
    QCOMPARE(plugin->windowsCreated.first(), attach.mw.data());

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));
    QTRY_COMPARE_WITH_TIMEOUT(attach.mw->viewManager()->activeContainer()->count(), 1, 10000);

    // Trigger Ctrl+Shift+N
    QAction *newWindowAction = attach.mw->actionCollection()->action(QStringLiteral("new-window"));
    QVERIFY2(newWindowAction, "new-window action not found");
    newWindowAction->trigger();

    QPointer<MainWindow> newMw;
    QTRY_VERIFY_WITH_TIMEOUT((newMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QVERIFY(newMw);

    // The plugin should have been registered on the new MainWindow too.
    QTRY_COMPARE_WITH_TIMEOUT(plugin->windowsCreated.size(), 2, 10000);
    QVERIFY2(plugin->windowsCreated.contains(newMw.data()), "Plugin was not registered on the new MainWindow");

    delete newMw.data();
    delete attach.mw.data();
}

void TmuxIntegrationTest::testRemoteConnectionRequestOpensTmuxWindow()
{
    // Exercise the GUI request all the way through Application and the real
    // TmuxProcessBridge. A fake ssh executable records the askpass environment
    // and then executes the remote tmux argv locally.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    const QString wrapperDir = m_tmuxTmpDir.path() + QStringLiteral("/gui-remote-wrapper");
    QVERIFY(QDir().mkpath(wrapperDir));
    const QString wrapperPath = wrapperDir + QStringLiteral("/ssh");
    const QString askpassStamp = wrapperDir + QStringLiteral("/askpass");
    const QString askpassModeStamp = wrapperDir + QStringLiteral("/askpass-mode");
    {
        QFile wrapper(wrapperPath);
        QVERIFY(wrapper.open(QIODevice::WriteOnly | QIODevice::Truncate));
        wrapper.write("#!/bin/sh\n");
        wrapper.write("printf '%s\\n' \"$SSH_ASKPASS\" > \"");
        wrapper.write(askpassStamp.toUtf8());
        wrapper.write("\"\n");
        wrapper.write("printf '%s\\n' \"$SSH_ASKPASS_REQUIRE\" > \"");
        wrapper.write(askpassModeStamp.toUtf8());
        wrapper.write("\"\n");
        wrapper.write("exec \"$@\"\n");
    }
    QVERIFY(QFile::setPermissions(wrapperPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

    // Intentionally leaked — see the note in testNewMainWindowFromTmuxPane.
    auto *app = new Application(makeTestAppParser(), {});
    MainWindow *requestingWindow = app->newMainWindow();

    TmuxConnectionOptions options;
    options.displayName = QStringLiteral("Test Remote");
    options.rshCommand = {wrapperPath};
    options.tmuxPath = tmuxPath;
    options.socketPath = ctx.socketPath;
    options.sessionName = ctx.sessionName;
    Q_EMIT requestingWindow->remoteTmuxConnectionRequested(options);

    QPointer<MainWindow> remoteWindow;
    QTRY_VERIFY_WITH_TIMEOUT((remoteWindow = findOtherMainWindow(requestingWindow)) != nullptr, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(remoteWindow && remoteWindow->isVisible(), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(remoteWindow && !remoteWindow->viewManager()->sessions().isEmpty(), 10000);

    auto *bridge = remoteWindow->findChild<TmuxProcessBridge *>();
    QVERIFY(bridge);
    QCOMPARE(bridge->rshCommand(), QStringList({wrapperPath}));
    QCOMPARE(bridge->tmuxPath(), tmuxPath);
    QCOMPARE(bridge->tmuxArgs(), QStringList({QStringLiteral("-S"), ctx.socketPath}));
    QCOMPARE(bridge->controller()->sessionName(), ctx.sessionName);

    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(askpassStamp), 5000);
    QFile askpassFile(askpassStamp);
    QVERIFY(askpassFile.open(QIODevice::ReadOnly));
    const QString askpassPath = QString::fromUtf8(askpassFile.readAll()).trimmed();
    QVERIFY2(!askpassPath.isEmpty(), "GUI remote connection did not configure SSH_ASKPASS");
    QVERIFY2(QFileInfo(askpassPath).isExecutable(), qPrintable(QStringLiteral("SSH_ASKPASS is not executable: %1").arg(askpassPath)));

    QFile askpassModeFile(askpassModeStamp);
    QVERIFY(askpassModeFile.open(QIODevice::ReadOnly));
    QCOMPARE(QString::fromUtf8(askpassModeFile.readAll()).trimmed(), QStringLiteral("force"));

    delete remoteWindow.data();
    delete requestingWindow;
}

void TmuxIntegrationTest::testNewMainWindowFromTmuxPaneSplitsTabs()
{
    // Ctrl+Shift+N on a tmux-attached pane should behave like New Tab + Detach
    // Tab: one kmux MainWindow for each tmux window, each with exactly one tab.
    // Previously both the original and the new MainWindow ended up showing all
    // tmux windows (so 2 tabs in each).
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
        kill.waitForFinished(5000);
    });

    // Intentionally leaked — see note in testNewMainWindowFromTmuxPane.
    auto *app = new Application(makeTestAppParser(), {});

    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QCOMPARE(controller->windowCount(), 1);

    Session *origSession = attach.mw->viewManager()->sessions().first();
    int origPaneId = controller->paneIdForSession(origSession);
    QVERIFY(origPaneId >= 0);
    int origWindowId = controller->windowIdForPane(origPaneId);
    QVERIFY(origWindowId >= 0);

    QAction *newWindowAction = attach.mw->actionCollection()->action(QStringLiteral("new-window"));
    QVERIFY2(newWindowAction, "new-window action not found");
    newWindowAction->trigger();

    // tmux itself should gain a second window — confirm via list-windows
    // subprocess so we see ground truth regardless of how the source
    // controller chooses to surface it as tabs.
    auto countTmuxWindows = [&]() {
        QProcess listWindows;
        listWindows.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-windows"), QStringLiteral("-t"), ctx.sessionName});
        if (!listWindows.waitForFinished(5000)) {
            return -1;
        }
        const QString out = QString::fromUtf8(listWindows.readAllStandardOutput()).trimmed();
        return out.isEmpty() ? 0 : int(out.split(QLatin1Char('\n'), Qt::SkipEmptyParts).size());
    };
    QTRY_COMPARE_WITH_TIMEOUT(countTmuxWindows(), 2, 10000);

    // The original kmux window must keep exactly its original tab — not grow
    // a second one for the newly created tmux window.
    QTRY_VERIFY_WITH_TIMEOUT(controller->windowToTabIndex().contains(origWindowId), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(controller->windowToTabIndex().size(), 1, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);
    QCOMPARE(container->tabBar()->count(), 1);

    // A second kmux MainWindow should appear, showing only the newly created
    // tmux window — not a duplicate of both tabs.
    QPointer<MainWindow> newMw;
    QTRY_VERIFY_WITH_TIMEOUT((newMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QVERIFY(newMw);

    auto *newContainer = newMw->viewManager()->activeContainer();
    QVERIFY(newContainer);
    QTRY_COMPARE_WITH_TIMEOUT(newContainer->count(), 1, 10000);
    QCOMPARE(newContainer->tabBar()->count(), 1);

    QTRY_VERIFY_WITH_TIMEOUT(!newMw->viewManager()->sessions().isEmpty(), 10000);
    auto *newController = TmuxControllerRegistry::instance()->controllerForSession(newMw->viewManager()->sessions().first());
    QVERIFY2(newController, "New MainWindow's session is not attached to any tmux controller");
    QTRY_COMPARE_WITH_TIMEOUT(newController->windowToTabIndex().size(), 1, 10000);

    QTRY_VERIFY_WITH_TIMEOUT(newController->activePaneId() >= 0, 10000);
    const int newMwActiveWindowId = newController->windowIdForPane(newController->activePaneId());
    QVERIFY(newMwActiveWindowId >= 0);
    QVERIFY2(newMwActiveWindowId != origWindowId, "New MainWindow is showing the original tmux window, not the newly created one");
    QVERIFY2(!newController->windowToTabIndex().contains(origWindowId), "New MainWindow has a tab for the original tmux window");

    delete newMw.data();
    delete attach.mw.data();
}

void TmuxIntegrationTest::testDetachViewBreaksPane()
{
    // Ctrl+Shift+H (detach-view action) on a tmux pane should break the pane
    // out into a new tmux window (= new Konsole tab).
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Start with a 2-pane window so there's something to break out
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);

    // Wait for the 2-pane splitter to appear
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *s = container->viewSplitterAt(0);
            return s && s->findChildren<TerminalDisplay *>().size() == 2;
        }(),
        10000);
    QCOMPARE(container->count(), 1);

    // Trigger the detach-view action (Ctrl+Shift+H)
    QAction *detachAction = attach.mw->actionCollection()->action(QStringLiteral("detach-view"));
    QVERIFY2(detachAction, "detach-view action not found");
    detachAction->trigger();

    // A new tab should appear with the broken-out pane
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);

    // Each tab should have exactly 1 pane
    for (int i = 0; i < container->count(); ++i) {
        auto *s = container->viewSplitterAt(i);
        QVERIFY(s);
        QCOMPARE(s->findChildren<TerminalDisplay *>().size(), 1);
    }

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QCOMPARE(controller->windowCount(), 2);

    // Tab bar should be visible with 2 tabs
    QTRY_VERIFY_WITH_TIMEOUT(container->tabBar()->isVisible(), 5000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testDetachTabFromTmuxCreatesNewKmuxWindow()
{
    // Detaching a tab in a tmux-attached kmux window should move that tmux
    // window into a new kmux MainWindow, leaving the original window with
    // no tab for it.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        // kill-server covers any additional sessions the implementation may
        // have created on this socket.
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
        kill.waitForFinished(5000);
    });

    // Add a second tmux window so we have 2 kmux tabs to work with.
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    // Split the second window (the one we'll detach) into two panes, so the
    // teardown has to clean up multiple pane sessions in one window — this
    // matches the real-world case where detach-tab can leave a stale empty
    // tab behind if intermediate splitter states aren't handled correctly.
    QProcess splitPane;
    splitPane.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("split-window"),
                     QStringLiteral("-t"),
                     ctx.sessionName + QStringLiteral(":1"),
                     QStringLiteral("sleep 60")});
    QVERIFY(splitPane.waitForFinished(5000));
    QCOMPARE(splitPane.exitCode(), 0);

    // Intentionally leaked — see note in testNewMainWindowFromTmuxPane.
    auto *app = new Application(makeTestAppParser(), {});

    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_COMPARE_WITH_TIMEOUT(controller->windowCount(), 2, 10000);

    // Wait for the split to be visible as 2 panes in kmux.
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            for (int i = 0; i < container->count(); ++i) {
                auto *s = container->viewSplitterAt(i);
                if (s && s->findChildren<TerminalDisplay *>().size() == 2) {
                    return true;
                }
            }
            return false;
        }(),
        10000);

    // Focus tab 1, the multi-pane one we'll detach. OtherFocusReason
    // matches the pre-2-arg-API behaviour: the test is positioning
    // itself, not asserting on the tmux echo path that
    // ShortcutFocusReason would trigger.
    container->setCurrentIndex(1, Qt::OtherFocusReason);
    QCOMPARE(container->currentIndex(), 1);

    // Map each tab to its tmux window ID so we can assert on "which window
    // went where" after detach.
    auto windowIdForTab = [&](int tabIdx) {
        const auto windowToTab = controller->windowToTabIndex();
        for (auto it = windowToTab.constBegin(); it != windowToTab.constEnd(); ++it) {
            if (it.value() == tabIdx) {
                return it.key();
            }
        }
        return -1;
    };
    int detachedWindowId = windowIdForTab(1);
    int remainingWindowId = windowIdForTab(0);
    QVERIFY(detachedWindowId >= 0);
    QVERIFY(remainingWindowId >= 0);
    QVERIFY(detachedWindowId != remainingWindowId);

    // Trigger the Detach Tab action on the currently active tab.
    QAction *detachTabAction = attach.mw->actionCollection()->action(QStringLiteral("detach-tab"));
    QVERIFY2(detachTabAction, "detach-tab action not found");
    detachTabAction->trigger();

    // Original MainWindow should now have only the remaining tmux window.
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);
    // The tab bar itself should reflect that — no stale tab for the detached
    // window left behind.
    QCOMPARE(container->tabBar()->count(), 1);
    QVERIFY2(!controller->windowToTabIndex().contains(detachedWindowId), "Detached window still has a tab index in the source controller");
    // The single remaining tab's splitter must have live panes (not a blank page).
    {
        auto *remainingSplitter = container->viewSplitterAt(0);
        QVERIFY(remainingSplitter);
        QVERIFY2(remainingSplitter->findChildren<TerminalDisplay *>().size() >= 1, "Remaining tab is blank (has no TerminalDisplay children)");
    }
    QTRY_COMPARE_WITH_TIMEOUT(controller->windowIdForPane(controller->activePaneId()), remainingWindowId, 10000);

    // A new kmux MainWindow should appear, displaying only the detached tmux window.
    QPointer<MainWindow> newMw;
    QTRY_VERIFY_WITH_TIMEOUT((newMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QVERIFY(newMw);

    auto *newContainer = newMw->viewManager()->activeContainer();
    QVERIFY(newContainer);
    QTRY_COMPARE_WITH_TIMEOUT(newContainer->count(), 1, 10000);

    QTRY_VERIFY_WITH_TIMEOUT(!newMw->viewManager()->sessions().isEmpty(), 10000);
    auto *newController = TmuxControllerRegistry::instance()->controllerForSession(newMw->viewManager()->sessions().first());
    QVERIFY2(newController, "New MainWindow's session is not attached to any tmux controller");
    QTRY_VERIFY_WITH_TIMEOUT(newController->activePaneId() >= 0, 10000);
    QCOMPARE(newController->windowIdForPane(newController->activePaneId()), detachedWindowId);

    delete newMw.data();
    delete attach.mw.data();
}

void TmuxIntegrationTest::testDetachTabFromTmuxViaContainerSignal()
{
    // Detach-tab is reachable from three places: the "detach-tab" action
    // (hotkey), the right-click tab context menu, and tab-bar drag. The
    // hotkey goes through ViewManager::detachActiveTab, but the other two
    // emit TabbedViewContainer::detachTab directly, landing in
    // ViewManager::detachTab. Both must take the tmux-aware path.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
        kill.waitForFinished(5000);
    });

    // Two-window session so we have more than one tab.
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    auto *app = new Application(makeTestAppParser(), {});

    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_COMPARE_WITH_TIMEOUT(controller->windowCount(), 2, 10000);

    auto windowIdForTab = [&](int tabIdx) {
        const auto windowToTab = controller->windowToTabIndex();
        for (auto it = windowToTab.constBegin(); it != windowToTab.constEnd(); ++it) {
            if (it.value() == tabIdx) {
                return it.key();
            }
        }
        return -1;
    };
    int detachedWindowId = windowIdForTab(1);
    int remainingWindowId = windowIdForTab(0);
    QVERIFY(detachedWindowId >= 0);
    QVERIFY(remainingWindowId >= 0);

    // Emit the detachTab signal on the container — same path the right-click
    // context menu uses. Deliberately NOT going through the action.
    Q_EMIT container->detachTab(1);

    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);
    QCOMPARE(container->tabBar()->count(), 1);
    QVERIFY2(!controller->windowToTabIndex().contains(detachedWindowId),
             "Detached window still has a tab index in the source controller after context-menu detach");
    QTRY_COMPARE_WITH_TIMEOUT(controller->windowIdForPane(controller->activePaneId()), remainingWindowId, 10000);

    QPointer<MainWindow> newMw;
    QTRY_VERIFY_WITH_TIMEOUT((newMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QVERIFY(newMw);
    auto *newContainer = newMw->viewManager()->activeContainer();
    QTRY_COMPARE_WITH_TIMEOUT(newContainer->count(), 1, 10000);

    delete newMw.data();
    delete attach.mw.data();
}

void TmuxIntegrationTest::testMergeTabBackFromTmux()
{
    // The inverse of detach-tab: invoking merge-tab on a detached MainWindow
    // should move that tmux window's tab back to the canonical MainWindow
    // (picked by "most visible tabs", tie-break to first-registered) and
    // close the detached one.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
        kill.waitForFinished(5000);
    });

    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));

    auto *app = new Application(makeTestAppParser(), {});

    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    auto windowIdForTab = [&](int tabIdx) {
        const auto windowToTab = controller->windowToTabIndex();
        for (auto it = windowToTab.constBegin(); it != windowToTab.constEnd(); ++it) {
            if (it.value() == tabIdx) {
                return it.key();
            }
        }
        return -1;
    };
    int detachedWindowId = windowIdForTab(1);
    QVERIFY(detachedWindowId >= 0);

    // Detach tab 1 — produces a restricted MainWindow for detachedWindowId.
    container->setCurrentIndex(1, Qt::OtherFocusReason);
    QAction *detachAction = attach.mw->actionCollection()->action(QStringLiteral("detach-tab"));
    QVERIFY(detachAction);
    detachAction->trigger();

    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);
    QPointer<MainWindow> detachedMw;
    QTRY_VERIFY_WITH_TIMEOUT((detachedMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QVERIFY(detachedMw);

    // Trigger merge-tab on the detached MainWindow.
    QAction *mergeAction = detachedMw->actionCollection()->action(QStringLiteral("merge-tab"));
    QVERIFY2(mergeAction, "merge-tab action not found on detached MainWindow");
    mergeAction->trigger();

    // The detached MainWindow should go away.
    QTRY_VERIFY_WITH_TIMEOUT(detachedMw.isNull(), 10000);

    // The canonical MainWindow should have the tab back.
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);
    QVERIFY2(controller->windowToTabIndex().contains(detachedWindowId), "Merged window ID is not in the canonical controller's window->tab map");

    delete attach.mw.data();
}

void TmuxIntegrationTest::testMergeTabBackPicksWindowWithMostTabs()
{
    // When multiple candidate MainWindows are attached to the same tmux
    // session, merge-tab picks the one with the most visible tabs.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
        kill.waitForFinished(5000);
    });

    // 4 tmux windows total.
    for (int i = 0; i < 3; ++i) {
        QProcess p;
        p.start(tmuxPath,
                {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
        QVERIFY(p.waitForFinished(5000));
    }

    auto *app = new Application(makeTestAppParser(), {});

    // Attach two independent MainWindows to the same tmux session.
    TmuxTestFixture::AttachResult attachA;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attachA);
    attachA.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attachA.mw));
    QTRY_COMPARE_WITH_TIMEOUT(attachA.container->count(), 4, 10000);

    TmuxTestFixture::AttachResult attachB;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attachB);
    attachB.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attachB.mw));
    QTRY_COMPARE_WITH_TIMEOUT(attachB.container->count(), 4, 10000);

    auto *controllerA = TmuxControllerRegistry::instance()->controllerForSession(attachA.mw->viewManager()->sessions().first());
    auto *controllerB = TmuxControllerRegistry::instance()->controllerForSession(attachB.mw->viewManager()->sessions().first());
    QVERIFY(controllerA);
    QVERIFY(controllerB);
    QVERIFY(controllerA != controllerB);

    // Pick the window currently at tab 0 in A; we'll both hide it on B and
    // detach it from A, so the merge-back target decision is unambiguous.
    int targetWindowId = -1;
    for (auto it = controllerA->windowToTabIndex().constBegin(); it != controllerA->windowToTabIndex().constEnd(); ++it) {
        if (it.value() == 0) {
            targetWindowId = it.key();
            break;
        }
    }
    QVERIFY(targetWindowId >= 0);

    // Hide targetWindowId + one other on B, so B has 2 visible tabs and
    // does NOT contain targetWindowId after the merge step.
    const QList<int> bWindows = controllerB->windowToTabIndex().keys();
    QCOMPARE(bWindows.size(), 4);
    controllerB->hideWindow(targetWindowId);
    for (int wId : bWindows) {
        if (wId != targetWindowId) {
            controllerB->hideWindow(wId);
            break;
        }
    }
    QTRY_COMPARE_WITH_TIMEOUT(attachB.container->count(), 2, 10000);

    // Detach A's tab 0 (= targetWindowId), creating a restricted MainWindow C.
    attachA.container->setCurrentIndex(0, Qt::OtherFocusReason);
    QAction *detachAction = attachA.mw->actionCollection()->action(QStringLiteral("detach-tab"));
    QVERIFY(detachAction);
    detachAction->trigger();

    QTRY_COMPARE_WITH_TIMEOUT(attachA.container->count(), 3, 10000);

    // Find the new detached MainWindow (excludes both attachA and attachB).
    QPointer<MainWindow> mainC;
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            const auto widgets = QApplication::topLevelWidgets();
            for (QWidget *w : widgets) {
                auto *mw = qobject_cast<MainWindow *>(w);
                if (!mw || mw == attachA.mw.data() || mw == attachB.mw.data()) {
                    continue;
                }
                mainC = mw;
                return true;
            }
            return false;
        }(),
        10000);
    QVERIFY(mainC);

    auto *controllerC = TmuxControllerRegistry::instance()->controllerForSession(mainC->viewManager()->sessions().first());
    QTRY_VERIFY_WITH_TIMEOUT(controllerC && controllerC->activePaneId() >= 0, 10000);
    int detachedWindowId = controllerC->windowIdForPane(controllerC->activePaneId());
    QCOMPARE(detachedWindowId, targetWindowId);

    // Before merge: A has 3 visible tabs, B has 2, C has 1. A should win.
    QCOMPARE(controllerA->windowToTabIndex().size(), 3);
    QCOMPARE(controllerB->windowToTabIndex().size(), 2);

    QAction *mergeAction = mainC->actionCollection()->action(QStringLiteral("merge-tab"));
    QVERIFY(mergeAction);
    mergeAction->trigger();

    QTRY_VERIFY_WITH_TIMEOUT(mainC.isNull(), 10000);

    // The merged window should appear on A (most tabs), not B.
    QTRY_VERIFY_WITH_TIMEOUT(controllerA->windowToTabIndex().contains(detachedWindowId), 10000);
    QCOMPARE(attachA.container->count(), 4);
    QVERIFY2(!controllerB->windowToTabIndex().contains(detachedWindowId), "Merged into MainWindow B (2 tabs) instead of A (3 tabs)");
    QCOMPARE(attachB.container->count(), 2);

    delete attachA.mw.data();
    delete attachB.mw.data();
}

void TmuxIntegrationTest::testMergeTabBackPreservesPaneContent()
{
    // The content visible in a tmux pane before detach must still be present
    // after merge-back. tmux retains the pane history while we're away; the
    // merge flow has to re-capture it into the freshly created kmux Session.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
        kill.waitForFinished(5000);
    });

    // Second window runs bash so we can send commands producing distinctive output.
    QProcess newWindow;
    newWindow.start(
        tmuxPath,
        {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("bash --norc --noprofile")});
    QVERIFY(newWindow.waitForFinished(5000));

    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName + QStringLiteral(":1"),
                    QStringLiteral("echo 'MERGE_TEST_MARKER'"),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QTest::qWait(500);

    auto *app = new Application(makeTestAppParser(), {});

    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *container = attach.mw->viewManager()->activeContainer();
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    // Find the tmux window ID shown at tab 1 — that's the one we'll detach.
    int detachedWindowId = -1;
    for (auto it = controller->windowToTabIndex().constBegin(); it != controller->windowToTabIndex().constEnd(); ++it) {
        if (it.value() == 1) {
            detachedWindowId = it.key();
            break;
        }
    }
    QVERIFY(detachedWindowId >= 0);

    const QList<int> panesBefore = controller->panesForWindow(detachedWindowId);
    QCOMPARE(panesBefore.size(), 1);
    Session *sessionBefore = controller->sessionForPane(panesBefore.first());
    QVERIFY(sessionBefore);

    // Wait for capture-pane from the initial attach to inject the marker.
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(sessionBefore).contains(QStringLiteral("MERGE_TEST_MARKER")), 10000);

    // Detach the tab carrying the content.
    container->setCurrentIndex(1, Qt::OtherFocusReason);
    QAction *detachAction = attach.mw->actionCollection()->action(QStringLiteral("detach-tab"));
    QVERIFY(detachAction);
    detachAction->trigger();

    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);
    QPointer<MainWindow> detachedMw;
    QTRY_VERIFY_WITH_TIMEOUT((detachedMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QVERIFY(detachedMw);

    // Merge back.
    QAction *mergeAction = detachedMw->actionCollection()->action(QStringLiteral("merge-tab"));
    QVERIFY(mergeAction);
    mergeAction->trigger();

    QTRY_VERIFY_WITH_TIMEOUT(detachedMw.isNull(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(controller->windowToTabIndex().contains(detachedWindowId), 10000);

    // The newly-created Session for the reattached pane should show the
    // same marker once capture-pane finishes replaying the history.
    const QList<int> panesAfter = controller->panesForWindow(detachedWindowId);
    QCOMPARE(panesAfter.size(), 1);
    Session *sessionAfter = controller->sessionForPane(panesAfter.first());
    QVERIFY(sessionAfter);
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(sessionAfter).contains(QStringLiteral("MERGE_TEST_MARKER")), 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testDetachFromTmuxAction()
{
    // The detach-from-tmux action should exist in the action collection
    // and trigger a tmux detach — the tmux subprocess disconnects but the
    // tmux server keeps running.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    QAction *detachAction = attach.mw->actionCollection()->action(QStringLiteral("detach-from-tmux"));
    QVERIFY2(detachAction, "detach-from-tmux action not found");

    // Watch for the bridge disconnecting after detach
    QSignalSpy disconnectSpy(attach.bridge, &TmuxProcessBridge::disconnected);

    detachAction->trigger();

    // The bridge should disconnect (tmux control client exits on detach)
    QTRY_VERIFY_WITH_TIMEOUT(disconnectSpy.count() >= 1, 10000);

    // The tmux server itself should still be running — we can still query it
    QProcess listSessions;
    listSessions.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-sessions")});
    QVERIFY(listSessions.waitForFinished(5000));
    QCOMPARE(listSessions.exitCode(), 0);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testNewTmuxSessionAction()
{
    // Triggering the new-tmux-session action should ask tmux to create a brand
    // new session on the same server and switch the control client to it. The
    // server should grow from 1 to 2 sessions and the controller's session id
    // should change to the newly created one.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        // kill-server tears down whatever sessions the action created on top
        // of our seed session — we don't know their tmux-assigned names.
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
        kill.waitForFinished(5000);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionId() >= 0, 10000);
    const int initialSessionId = controller->sessionId();

    QAction *newSessionAction = attach.mw->actionCollection()->action(QStringLiteral("new-tmux-session"));
    QVERIFY2(newSessionAction, "new-tmux-session action not found");

    newSessionAction->trigger();

    // tmux replies with the new session id, the controller issues switch-client,
    // and tmux follows up with %session-changed — at which point the controller
    // re-initialises against the new session.
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionId() != initialSessionId && controller->sessionId() >= 0, 10000);

    QProcess listSessions;
    listSessions.start(tmuxPath,
                       {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-sessions"), QStringLiteral("-F"), QStringLiteral("#{session_id}")});
    QVERIFY(listSessions.waitForFinished(5000));
    QCOMPARE(listSessions.exitCode(), 0);
    const QStringList serverSessions = QString::fromUtf8(listSessions.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QCOMPARE(serverSessions.size(), 2);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testNewTmuxSessionThenSplitPane()
{
    // After new-tmux-session has switched the controller to a freshly created
    // session, hitting the split-view keyboard shortcut should land the split
    // in *that* session — not leak back into the seed session. We drive the
    // shortcut (Ctrl+Shift+( / split-view-left-right) through the real action
    // collection rather than calling controller->requestSplitPane directly,
    // because the bug we're guarding against lives in the focus / current-
    // session lookup that splitView() does on the way to the controller.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-server")});
        kill.waitForFinished(5000);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Rename the seed session to "0" so it lex-sorts *before* the auto-named
    // new session ("1"). This matches what real users see: when kmux launches
    // without an explicit -s argument, tmux auto-names the seed session "0",
    // and tmux's `list-panes -a` (used by the controller to rediscover the
    // active pane after switch-client) iterates sessions in lex order by name.
    // Without this rename, the seed sorts after "1" and the bug is hidden.
    {
        QProcess rename;
        rename.start(tmuxPath,
                     {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("rename-session"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("0")});
        QVERIFY(rename.waitForFinished(5000));
        QCOMPARE(rename.exitCode(), 0);
    }

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionId() >= 0, 10000);
    const int initialSessionId = controller->sessionId();

    QAction *newSessionAction = attach.mw->actionCollection()->action(QStringLiteral("new-tmux-session"));
    QVERIFY2(newSessionAction, "new-tmux-session action not found");
    newSessionAction->trigger();

    // Wait for the switch to complete: session id changes, then the controller
    // re-discovers the active pane on the freshly attached session.
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionId() != initialSessionId && controller->sessionId() >= 0, 10000);
    const int newSessionId = controller->sessionId();
    QTRY_VERIFY_WITH_TIMEOUT(controller->activePaneId() >= 0, 10000);

    QAction *splitAction = attach.mw->actionCollection()->action(QStringLiteral("split-view-left-right"));
    QVERIFY2(splitAction, "split-view-left-right action not found");
    splitAction->trigger();

    auto countPanesForSession = [&](int sessionId) {
        QProcess listPanes;
        listPanes.start(tmuxPath,
                        {QStringLiteral("-S"),
                         ctx.socketPath,
                         QStringLiteral("list-panes"),
                         QStringLiteral("-s"),
                         QStringLiteral("-t"),
                         QStringLiteral("$") + QString::number(sessionId),
                         QStringLiteral("-F"),
                         QStringLiteral("#{pane_id}")});
        if (!listPanes.waitForFinished(5000)) {
            return -1;
        }
        if (listPanes.exitCode() != 0) {
            return -1;
        }
        return static_cast<int>(QString::fromUtf8(listPanes.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts).size());
    };

    // The split should land in the new session (2 panes), and the seed session
    // should remain untouched (1 pane).
    QTRY_COMPARE_WITH_TIMEOUT(countPanesForSession(newSessionId), 2, 10000);
    QCOMPARE(countPanesForSession(initialSessionId), 1);

    delete attach.mw.data();
}

// Pressing the tmux prefix (default C-b) on the kmux window opens the prefix
// palette populated from tmux's own `list-keys -T prefix`. The next keystroke
// resolves to a binding and the raw tmux command is sent back through the
// gateway — here, `d` → `detach-client`, which disconnects the control client.
void TmuxIntegrationTest::testTmuxPrefixPaletteDetach()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    // Wait until prefix + bindings are loaded (both show-options and list-keys
    // responses have landed), otherwise the palette would be empty.
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);
    QCOMPARE(controller->prefixShortcut(), QKeySequence(Qt::CTRL | Qt::Key_B));

    // Pressing the tmux prefix shortcut on the main window should invoke the
    // palette action.
    QSignalSpy disconnectSpy(attach.bridge, &TmuxProcessBridge::disconnected);
    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);

    // The palette is a child QFrame of the window; find it.
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QVERIFY(palette->hasFocus());

    // Press `d` — tmux's default binding is `detach-client`.
    QTest::keyClick(palette, Qt::Key_D);

    // The bridge should disconnect (tmux control client exits on detach)
    QTRY_VERIFY_WITH_TIMEOUT(disconnectSpy.count() >= 1, 10000);

    delete attach.mw.data();
}

// C-b n → tmux's default `next-window`. With two tmux windows, invoking the
// prefix palette and pressing `n` must advance tmux to the next window, which
// kmux observes via %session-window-changed → active pane moves to the other
// window's pane.
void TmuxIntegrationTest::testTmuxPrefixPaletteNextWindow()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Create a second window so there's somewhere to switch to.
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    // Make sure we attach with window 0 active so `next-window` advances to
    // the new one we just created.
    QProcess selectFirst;
    selectFirst.start(
        tmuxPath,
        {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("select-window"), QStringLiteral("-t"), QStringLiteral("%1:0").arg(ctx.sessionName)});
    QVERIFY(selectFirst.waitForFinished(5000));

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(controller->windowCount() >= 2 && controller->activePaneId() >= 0, 10000);

    int initialWindowId = controller->windowIdForPane(controller->activePaneId());
    QVERIFY(initialWindowId >= 0);

    // Open the palette with the tmux prefix.
    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);

    // Press `n` — tmux's default binding is `next-window`.
    QTest::keyClick(palette, Qt::Key_N);

    // Wait for tmux to advance the active window. The active pane should now
    // belong to a different window from the one we started on.
    QTRY_VERIFY_WITH_TIMEOUT(controller->activePaneId() >= 0 && controller->windowIdForPane(controller->activePaneId()) != initialWindowId, 10000);

    // And kmux's view container should have followed — the tab for the new
    // active window is the one currently shown.
    int newWindowId = controller->windowIdForPane(controller->activePaneId());
    int expectedTabIndex = controller->windowToTabIndex().value(newWindowId, -1);
    QVERIFY(expectedTabIndex >= 0);
    QTRY_COMPARE_WITH_TIMEOUT(attach.mw->viewManager()->activeContainer()->currentIndex(), expectedTabIndex, 10000);

    // Keyboard focus should land on that new pane's TerminalDisplay — so a
    // following keystroke goes into the right shell, not the previous pane
    // or the (now-closed) palette.
    Session *newPaneSession = controller->sessionForPane(controller->activePaneId());
    QVERIFY(newPaneSession);
    const auto newPaneViews = newPaneSession->views();
    QVERIFY(!newPaneViews.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(QApplication::focusWidget(), static_cast<QWidget *>(newPaneViews.first()), 10000);

    delete attach.mw.data();
}

// Sibling of testTmuxPrefixPaletteNextWindow, but the row is *clicked* with the
// mouse instead of triggered by keystroke — the palette rows are selectable and
// clickable like the Ctrl+B w tree switcher's rows.
void TmuxIntegrationTest::testTmuxPrefixPaletteRowClickTriggersBinding()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Create a second window so `next-window` has somewhere to go.
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    QProcess selectFirst;
    selectFirst.start(
        tmuxPath,
        {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("select-window"), QStringLiteral("-t"), QStringLiteral("%1:0").arg(ctx.sessionName)});
    QVERIFY(selectFirst.waitForFinished(5000));

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);

    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(controller->windowCount() >= 2 && controller->activePaneId() >= 0, 10000);

    int initialWindowId = controller->windowIdForPane(controller->activePaneId());
    QVERIFY(initialWindowId >= 0);

    // Open the palette with the tmux prefix.
    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);

    QTreeView *tree = palette->treeView();
    QVERIFY(tree);
    QAbstractItemModel *model = tree->model();
    QVERIFY(model);

    // Find the row bound to `n` (next-window, a tmux default) in column 0.
    QModelIndex target;
    for (int i = 0; i < model->rowCount(); ++i) {
        const QModelIndex idx = model->index(i, 0);
        if (idx.data(Qt::DisplayRole).toString() == QStringLiteral("n")) {
            target = idx;
            break;
        }
    }
    QVERIFY2(target.isValid(), "palette should have a row bound to 'n' (next-window)");

    tree->scrollTo(target);
    const QRect rect = tree->visualRect(target);
    QVERIFY(rect.isValid());

    // Single-click selects the row (highlights it) but must NOT run the binding,
    // mirroring the Ctrl+B w tree switcher. The palette stays open and the
    // active window is unchanged.
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier, rect.center());
    QCOMPARE(tree->currentIndex().row(), target.row());
    QVERIFY(attach.mw->findChild<TmuxPrefixPalette *>() != nullptr);
    QCOMPARE(controller->windowIdForPane(controller->activePaneId()), initialWindowId);

    // Double-click runs the binding, exactly as pressing `n` would: the active
    // window advances and the palette closes.
    QTest::mouseDClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier, rect.center());

    QTRY_VERIFY_WITH_TIMEOUT(controller->activePaneId() >= 0 && controller->windowIdForPane(controller->activePaneId()) != initialWindowId, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(attach.mw->findChild<TmuxPrefixPalette *>() == nullptr, 5000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxPrefixPaletteChooseTreeWindow()
{
    // Ctrl+B w should dispatch the kmux-side `tmux-tree-switcher-windows`
    // QAction instead of forwarding `choose-tree -Zw` to tmux. This keeps
    // the chooser experience native — a TmuxTreeSwitcher rather than tmux's
    // own in-pane tree mode, whose UI never reaches a control-mode client.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);

    auto *windowsAction = attach.mw->viewManager()->actionCollection()->action(QStringLiteral("tmux-tree-switcher-windows"));
    QVERIFY(windowsAction);
    QSignalSpy windowsTriggered(windowsAction, &QAction::triggered);

    auto *sessionsAction = attach.mw->viewManager()->actionCollection()->action(QStringLiteral("tmux-tree-switcher-sessions"));
    QVERIFY(sessionsAction);
    QSignalSpy sessionsTriggered(sessionsAction, &QAction::triggered);

    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QTest::keyClick(palette, Qt::Key_W);

    // The palette defers the QAction trigger to the next event loop spin, so
    // give it a few iterations to fire. We explicitly check that the windows
    // action fired and the sessions action did not — tmux binds `w` to
    // `choose-tree -Zw`, which maps to the windows variant.
    QTRY_COMPARE_WITH_TIMEOUT(windowsTriggered.count(), 1, 5000);
    QCOMPARE(sessionsTriggered.count(), 0);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxPrefixPaletteChooseTreeSessionShowsCollapsedSessions()
{
    // Ctrl+B s should open a TmuxTreeSwitcher in Sessions mode: only the
    // session rows are visible at the top level, every session is collapsed
    // (windows/panes hidden) but expandable, and arrow + Enter navigation
    // switches the controller to the highlighted session.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctxA;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctxA);
    auto cleanupA = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctxA);
    });

    const QString sessionBName = ctxA.sessionName + QStringLiteral("-B");
    QProcess newSessionB;
    newSessionB.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctxA.socketPath,
                       QStringLiteral("new-session"),
                       QStringLiteral("-d"),
                       QStringLiteral("-s"),
                       sessionBName,
                       QStringLiteral("sleep 60")});
    QVERIFY(newSessionB.waitForFinished(5000));
    QCOMPARE(newSessionB.exitCode(), 0);
    auto cleanupB = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctxA.socketPath, QStringLiteral("kill-session"), QStringLiteral("-t"), sessionBName});
        kill.waitForFinished(5000);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctxA, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(controller->activePaneId() >= 0, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);
    const int initialSessionId = controller->sessionId();
    QVERIFY(initialSessionId >= 0);

    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QTest::keyClick(palette, Qt::Key_S);

    // The palette dispatches the QAction via QTimer::singleShot(0), so the
    // switcher appears on the next event-loop spin.
    TmuxTreeSwitcher *switcher = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((switcher = attach.mw->findChild<TmuxTreeSwitcher *>()) != nullptr, 5000);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    QCOMPARE(int(switcher->initialMode()), int(TmuxTreeSwitcher::InitialMode::Sessions));

    // Wait for queryTree to populate both sessions.
    QAbstractItemModel *model = switcher->treeView()->model();
    QTRY_COMPARE_WITH_TIMEOUT(model->rowCount(), 2, 10000);

    // Top level holds only sessions, each collapsed in the view but expandable.
    QModelIndex sessionAIdx;
    QModelIndex sessionBIdx;
    for (int i = 0; i < model->rowCount(); ++i) {
        QModelIndex idx = model->index(i, 0);
        QCOMPARE(idx.data(TmuxTreeModel::NodeTypeRole).toInt(), int(TmuxTreeModel::SessionNode));
        QVERIFY2(model->rowCount(idx) > 0, "session row should have window children in the model (expandable)");
        QVERIFY2(!switcher->treeView()->isExpanded(idx), "session row should be collapsed initially");
        if (idx.data(TmuxTreeModel::IdRole).toInt() == initialSessionId) {
            sessionAIdx = idx;
        } else {
            sessionBIdx = idx;
        }
    }
    QVERIFY(sessionAIdx.isValid());
    QVERIFY(sessionBIdx.isValid());

    // The active session is preselected at the SessionNode level so arrow
    // keys move between sessions, not into the active session's panes.
    QModelIndex preselected = switcher->treeView()->currentIndex();
    QCOMPARE(preselected.data(TmuxTreeModel::NodeTypeRole).toInt(), int(TmuxTreeModel::SessionNode));
    QCOMPARE(preselected.data(TmuxTreeModel::IdRole).toInt(), initialSessionId);

    // The switcher routes typing through its QLineEdit search bar, which
    // forwards arrow keys to the tree view via an event filter — that is the
    // path a real keystroke would take, so we drive keys through it.
    auto *searchInput = switcher->findChild<QLineEdit *>();
    QVERIFY(searchInput);

    // Right expands the current session, Left collapses it again — the user
    // can drill into windows/panes if they want, the collapse is just the
    // default.
    QTest::keyClick(searchInput, Qt::Key_Right);
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->isExpanded(sessionAIdx), 2000);
    QTest::keyClick(searchInput, Qt::Key_Left);
    QTRY_VERIFY_WITH_TIMEOUT(!switcher->treeView()->isExpanded(sessionAIdx), 2000);

    // Down moves the selection to the next collapsed session, then Enter
    // triggers tmux's switch-client to that session.
    QTest::keyClick(searchInput, Qt::Key_Down);
    QTRY_COMPARE_WITH_TIMEOUT(switcher->treeView()->currentIndex(), sessionBIdx, 2000);
    QTest::keyClick(searchInput, Qt::Key_Return);

    const int sessionBId = sessionBIdx.data(TmuxTreeModel::IdRole).toInt();
    QTRY_COMPARE_WITH_TIMEOUT(controller->sessionId(), sessionBId, 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxPrefixPaletteShowsActionLabelForChooseTree()
{
    // The palette keeps the raw tmux command ("choose-tree -Zw") in column 1
    // and surfaces the human-readable kmux QAction label ("Choose tmux Window")
    // in column 2, so the user sees both the source binding and where it will
    // actually dispatch.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);

    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);

    auto *model = palette->treeView()->model();
    QCOMPARE(model->columnCount(), 3);
    QString sessionsCmd, windowsCmd;
    QString sessionsLabel, windowsLabel;
    for (int i = 0; i < model->rowCount(); ++i) {
        QString key = model->index(i, 0).data().toString();
        QString cmd = model->index(i, 1).data().toString();
        QString label = model->index(i, 2).data().toString();
        if (key == QLatin1String("s")) {
            sessionsCmd = cmd;
            sessionsLabel = label;
        } else if (key == QLatin1String("w")) {
            windowsCmd = cmd;
            windowsLabel = label;
        }
    }
    // Column 1 preserves the raw tmux command so users can still see what the
    // binding would have sent to tmux.
    QVERIFY2(sessionsCmd.contains(QLatin1String("choose-tree")), qPrintable(QStringLiteral("s tmux command column missing raw command: %1").arg(sessionsCmd)));
    QVERIFY2(windowsCmd.contains(QLatin1String("choose-tree")), qPrintable(QStringLiteral("w tmux command column missing raw command: %1").arg(windowsCmd)));
    // Column 2 shows the human-readable QAction label for intercepted commands.
    QVERIFY2(!sessionsLabel.contains(QLatin1String("choose-tree")),
             qPrintable(QStringLiteral("s action label leaked raw tmux command: %1").arg(sessionsLabel)));
    QVERIFY2(!windowsLabel.contains(QLatin1String("choose-tree")), qPrintable(QStringLiteral("w action label leaked raw tmux command: %1").arg(windowsLabel)));
    QVERIFY(!sessionsLabel.isEmpty());
    QVERIFY(!windowsLabel.isEmpty());

    delete attach.mw.data();
}

// C-b C-b → tmux's default `send-prefix`. The first C-b opens the kmux prefix
// palette; the second must resolve to the matching binding and dispatch it
// through the gateway, causing tmux to write a literal C-b (\x02) into the
// pane's tty. Any app inside tmux that uses C-b as its own prefix or chord
// (readline, GNU screen, vim's <C-b>, etc.) relies on this passthrough — if
// the palette swallowed the second C-b, the file would stay empty.
void TmuxIntegrationTest::testTmuxPrefixPaletteSendsLiteralPrefixToPane()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Replace bash with `cat > outFile` so any byte typed into the pane lands
    // in a file we can inspect. The shell redirect creates the file before
    // cat reads any input — its existence is our "cat is ready" signal.
    const QString outFile = m_tmuxTmpDir.path() + QStringLiteral("/ctrlb-prefix.bin");
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("exec cat > %1").arg(outFile),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(outFile), 5000);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);
    QCOMPARE(controller->prefixShortcut(), QKeySequence(Qt::CTRL | Qt::Key_B));

    // First C-b — the kmux global QAction shortcut spawns the palette.
    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QVERIFY(palette->hasFocus());

    // Second C-b — the palette resolves the "C-b" token to the default
    // `send-prefix` binding, hands it to the gateway, then closes itself.
    QTest::keyClick(palette, Qt::Key_B, Qt::ControlModifier);
    QTRY_VERIFY_WITH_TIMEOUT(attach.mw->findChild<TmuxPrefixPalette *>() == nullptr, 5000);

    // cat's tty is in cooked mode — read() returns on a newline. Send Enter
    // through the active pane's TerminalDisplay (focus returned to it after
    // the palette closed) so cat reads "\x02\n" and writes it verbatim.
    Session *paneSession = controller->sessionForPane(controller->activePaneId());
    QVERIFY(paneSession);
    const auto views = paneSession->views();
    QVERIFY(!views.isEmpty());
    QTest::keyClick(views.first(), Qt::Key_Return);

    auto readFile = [&]() -> QByteArray {
        QFile f(outFile);
        if (!f.open(QIODevice::ReadOnly)) {
            return {};
        }
        return f.readAll();
    };
    QTRY_COMPARE_WITH_TIMEOUT(readFile(), QByteArray("\x02\n"), 10000);

    delete attach.mw.data();
}

// Sibling of testTmuxPrefixPaletteSendsLiteralPrefixToPane, but the pane runs a
// *TUI-style* program (alternate screen + raw/non-canonical tty) like claude or
// vim, rather than a cooked-mode `cat`. The user reported that C-b C-b (the tmux
// `send-prefix` chord — type a literal prefix byte into the focused program)
// appears to work for cooked programs but not TUIs. send-prefix is a pure tmux
// operation (tmux writes 0x02 to the pane's pty regardless of what's running),
// so this *should* pass for a TUI too; the test pins that down. The meaningful
// difference from the cooked case: raw mode delivers the byte immediately, so we
// assert on a bare "\x02" with no trailing Enter to flush a line buffer.
void TmuxIntegrationTest::testTmuxPrefixPaletteSendsLiteralPrefixToTuiPane()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Turn the pane into a TUI: enter the alternate screen and put the tty in
    // raw mode (no canonical line buffering, no echo), then exec cat so every
    // byte tmux delivers lands in outFile immediately — no Enter required. The
    // `> outFile` redirect creates the file before cat reads, so its existence
    // is our "the TUI is ready" signal. stty/printf run in the shell's cooked
    // mode (the line is executed only after we press Enter); raw mode takes
    // effect for cat, the program under test.
    const QString outFile = m_tmuxTmpDir.path() + QStringLiteral("/ctrlb-prefix-tui.bin");
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("stty raw -echo; printf '\\033[?1049h'; exec cat > %1").arg(outFile),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(outFile), 5000);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);
    QCOMPARE(controller->prefixShortcut(), QKeySequence(Qt::CTRL | Qt::Key_B));

    // First C-b — the kmux global QAction shortcut spawns the palette.
    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QVERIFY(palette->hasFocus());

    // Second C-b — the palette resolves "C-b" to the default `send-prefix`
    // binding and hands it to the gateway, then closes itself.
    QTest::keyClick(palette, Qt::Key_B, Qt::ControlModifier);
    Session *paneSession = controller->sessionForPane(controller->activePaneId());
    QVERIFY(paneSession);
    const auto views = paneSession->views();
    QVERIFY(!views.isEmpty());
    QTest::keyClick(views.first(), Qt::Key_C);

    // Do not wait for the remote mode query between chords: later prefixes
    // must not overtake letters still queued from earlier chords.
    for (int i = 0; i < 3; ++i) {
        QTest::keyClick(views.first(), Qt::Key_B, Qt::ControlModifier);
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_B, Qt::ControlModifier);
        QTest::keyClick(views.first(), Qt::Key_C);
    }
    QTRY_VERIFY_WITH_TIMEOUT(attach.mw->findChild<TmuxPrefixPalette *>() == nullptr, 5000);

    // Raw mode delivers both bytes without Enter. The next key must not be
    // consumed by the closing palette's still-installed application filter.
    auto readFile = [&]() -> QByteArray {
        QFile f(outFile);
        if (!f.open(QIODevice::ReadOnly)) {
            return {};
        }
        return f.readAll();
    };
    const QByteArray chord = QByteArray(1, '\x02') + 'c';
    const QByteArray expected = chord.repeated(4);
    QTRY_COMPARE_WITH_TIMEOUT(readFile(), expected, 10000);

    // A different prefix command can already have a mode query outstanding.
    // Both the letter and the next literal prefix must wait in the same queue.
    controller->executePrefixCommand(QStringLiteral("display-message -p prefix-order"));
    QTest::keyClick(views.first(), Qt::Key_A);
    QTest::keyClick(views.first(), Qt::Key_B, Qt::ControlModifier);
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_B, Qt::ControlModifier);
    QTest::keyClick(views.first(), Qt::Key_C);
    const QByteArray expectedWithPending = expected + 'a' + chord;
    QTRY_COMPARE_WITH_TIMEOUT(readFile(), expectedWithPending, 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxPrefixPaletteIgnoresBackgroundPaneSelection()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    const QString outFile = m_tmuxTmpDir.path() + QStringLiteral("/background-prefix.bin");
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("stty raw -echo; exec cat > %1").arg(outFile), tmuxPath, m_tmuxTmpDir.path(), ctx, 100, 30);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(outFile), 5000);

    QProcess background;
    background.start(
        tmuxPath,
        {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-dP"), QStringLiteral("-F"), QStringLiteral("#{window_id}")});
    QVERIFY(background.waitForFinished(5000));
    QCOMPARE(background.exitCode(), 0);
    const QString backgroundWindow = QString::fromUtf8(background.readAllStandardOutput()).trimmed();
    QVERIFY(backgroundWindow.startsWith(QLatin1Char('@')));
    background.start(tmuxPath,
                     {QStringLiteral("-S"),
                      ctx.socketPath,
                      QStringLiteral("split-window"),
                      QStringLiteral("-dP"),
                      QStringLiteral("-F"),
                      QStringLiteral("#{pane_id}"),
                      QStringLiteral("-t"),
                      backgroundWindow});
    QVERIFY(background.waitForFinished(5000));
    QCOMPARE(background.exitCode(), 0);
    const QString backgroundPane = QString::fromUtf8(background.readAllStandardOutput()).trimmed();
    QVERIFY(backgroundPane.startsWith(QLatin1Char('%')));

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));
    auto *container = attach.mw->viewManager()->activeContainer();
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixBindings().isEmpty(), 10000);
    const int visiblePaneId = 0;
    QTRY_COMPARE_WITH_TIMEOUT(controller->activePaneId(), visiblePaneId, 5000);
    Session *visibleSession = controller->sessionForPane(visiblePaneId);
    QVERIFY(visibleSession && !visibleSession->views().isEmpty());
    auto *display = visibleSession->views().first();
    QTRY_VERIFY_WITH_TIMEOUT(display->hasFocus() && display->isVisible(), 5000);
    const int visibleTab = container->currentIndex();

    // tmux broadcasts pane selections for background windows too. The palette
    // must keep targeting the visible pane even if one arrives while it is open.
    QTest::keyClick(display, Qt::Key_B, Qt::ControlModifier);
    QTRY_VERIFY_WITH_TIMEOUT(attach.mw->findChild<TmuxPrefixPalette *>() != nullptr, 5000);
    QSignalSpy selection(controller->gateway(), &TmuxGateway::windowPaneChanged);
    background.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("select-pane"), QStringLiteral("-t"), backgroundPane});
    QVERIFY(background.waitForFinished(5000));
    QCOMPARE(background.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(!selection.isEmpty(), 5000);
    QCOMPARE(selection.last().at(0).toInt(), backgroundWindow.mid(1).toInt());
    QCOMPARE(selection.last().at(1).toInt(), backgroundPane.mid(1).toInt());
    QCOMPARE(container->currentIndex(), visibleTab);
    QVERIFY(display->isVisible());

    QTest::keyClick(QApplication::focusWidget(), Qt::Key_B, Qt::ControlModifier);
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_C);
    auto readFile = [&]() -> QByteArray {
        QFile file(outFile);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    QTRY_COMPARE_WITH_TIMEOUT(readFile(), QByteArray(1, '\x02') + 'c', 5000);
    QCOMPARE(controller->activePaneId(), visiblePaneId);
    QCOMPARE(QApplication::focusWidget(), static_cast<QWidget *>(display));

    // Visiting that tab must still restore its server-selected pane.
    controller->requestSelectWindow(backgroundWindow.mid(1).toInt());
    QTRY_COMPARE_WITH_TIMEOUT(controller->activePaneId(), backgroundPane.mid(1).toInt(), 5000);
    const auto backgroundViews = controller->sessionForPane(backgroundPane.mid(1).toInt())->views();
    QVERIFY(!backgroundViews.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(backgroundViews.first()->hasFocus() && backgroundViews.first()->isVisible(), 5000);
    delete attach.mw.data();
}

// Regression for the user-reported intermittent "C-b C-b works in tmux but not
// kmux" on Wayland. The doubled-prefix gesture relies on the second press
// resolving to the send-prefix binding. Under Wayland the first key event after
// the palette grabs focus can arrive with its Ctrl modifier dropped (a
// modifier-state race), so the second C-b reaches the palette looking like a
// bare "b": it matches no prefix binding and the palette would discard it,
// closing without sending anything — the pane never sees the literal prefix.
//
// We can't make a compositor drop the modifier on demand, so we inject the exact
// QKeyEvent the race produces: the palette opens from a real Ctrl+B, then the
// second press is delivered as Key_B with NoModifier. A robust palette
// recognises this as a re-press of the prefix key and still dispatches
// send-prefix, so a bare 0x02 reaches the raw-mode pane.
void TmuxIntegrationTest::testTmuxPrefixPaletteSendsLiteralPrefixWhenSecondPressLosesCtrl()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Raw-mode TUI pane (no Enter needed to flush): every delivered byte lands in
    // outFile immediately. The `> outFile` redirect creates the file before cat
    // reads, so its existence is the "pane is ready" signal.
    const QString outFile = m_tmuxTmpDir.path() + QStringLiteral("/ctrlb-prefix-dropctrl.bin");
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("stty raw -echo; printf '\\033[?1049h'; exec cat > %1").arg(outFile),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(outFile), 5000);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);
    QCOMPARE(controller->prefixShortcut(), QKeySequence(Qt::CTRL | Qt::Key_B));

    // First C-b — opens the palette (real prefix chord, Ctrl intact).
    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QVERIFY(palette->hasFocus());

    // Second press WITHOUT Ctrl — the event the Wayland race produces. The fix
    // must recognise it as a prefix re-press and still dispatch send-prefix.
    QTest::keyClick(palette, Qt::Key_B, Qt::NoModifier);
    QTRY_VERIFY_WITH_TIMEOUT(attach.mw->findChild<TmuxPrefixPalette *>() == nullptr, 5000);

    auto readFile = [&]() -> QByteArray {
        QFile f(outFile);
        if (!f.open(QIODevice::ReadOnly)) {
            return {};
        }
        return f.readAll();
    };
    QTRY_COMPARE_WITH_TIMEOUT(readFile(), QByteArray("\x02"), 10000);

    delete attach.mw.data();
}

// REPRO of the C-b C-b failure the modifier-drop fix did NOT address: the second
// prefix press is lost when the palette isn't the focus widget. The palette
// captures the next key only via keyboard FOCUS — no keyboard grab, and the
// eventFilter ignores key events — so if focus is on the terminal pane when the
// second C-b arrives (the Wayland focus race), the prefix QAction fires again and
// reopens the palette instead of sending the literal prefix. Every other palette
// test injects the second key straight into the palette object, bypassing focus,
// which is why they pass; here we send it through realistic routing after
// simulating the focus slip. Guards the qApp-level key capture in
// TmuxPrefixPalette that makes the next-key handling focus-independent.
void TmuxIntegrationTest::testTmuxPrefixPaletteCbCbLostWhenUnfocused()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 28, 3);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Raw-mode pane so a delivered prefix byte (0x02) lands in outFile with no
    // Enter needed (which could be swallowed by a reopened palette).
    const QString outFile = m_tmuxTmpDir.path() + QStringLiteral("/ctrlb-prefix-unfocused.bin");
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("send-keys"), QStringLiteral("-t"), ctx.sessionName,
                    QStringLiteral("stty raw -echo; printf '\\033[?1049h'; exec cat > %1").arg(outFile), QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(outFile), 5000);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);

    // First C-b — opens the palette with focus.
    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QVERIFY(palette->hasFocus());

    // Simulate the Wayland focus race: focus slips back to the terminal pane just
    // after the palette opens. (On the user's session the compositor does this on
    // its own; we force it so the failure is deterministic.)
    Session *paneSession = controller->sessionForPane(controller->activePaneId());
    QVERIFY(paneSession);
    const auto views = paneSession->views();
    QVERIFY(!views.isEmpty());
    auto *display = views.first();
    display->setFocus(Qt::OtherFocusReason);
    QTest::qWait(200);

    // Second C-b — delivered to the focused widget (the pane), as a real keypress
    // would be. The palette must still capture it and dispatch send-prefix.
    QTest::keyClick(display, Qt::Key_B, Qt::ControlModifier);

    auto readFile = [&]() -> QByteArray {
        QFile f(outFile);
        if (!f.open(QIODevice::ReadOnly)) {
            return {};
        }
        return f.readAll();
    };
    // The literal prefix (0x02) reaches the pane, and the palette closes rather
    // than being reopened by the prefix QAction.
    QTRY_COMPARE_WITH_TIMEOUT(readFile(), QByteArray("\x02"), 8000);
    QVERIFY(attach.mw->findChild<TmuxPrefixPalette *>() == nullptr);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testControlClientCopyModeDoesNotCaptureControlProtocol()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    const QString inputFile = m_tmuxTmpDir.path() + QStringLiteral("/copy-mode-other-pane-input");
    const QString copyFile = m_tmuxTmpDir.path() + QStringLiteral("/copy-mode-pane-input");

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal(
            {TmuxTestFixture::pane(QStringLiteral("stty raw -echo; exec cat > %1").arg(inputFile), 30, 8),
             TmuxTestFixture::pane(QStringLiteral("printf 'copy mode source'; stty raw -echo; exec cat > %1").arg(copyFile), 30, 8, true)}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    QProcess listPanes;
    listPanes.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_id}")});
    QVERIFY(listPanes.waitForFinished(5000));
    QCOMPARE(listPanes.exitCode(), 0);
    const QStringList paneTokens = QString::fromUtf8(listPanes.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QCOMPARE(paneTokens.size(), 2);
    const int inputPaneId = paneTokens[0].mid(1).toInt();
    const int copyPaneId = paneTokens[1].mid(1).toInt();

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(copyPaneId) && controller->sessionForPane(inputPaneId), 10000);
    Session *copySession = controller->sessionForPane(copyPaneId);
    Session *inputSession = controller->sessionForPane(inputPaneId);
    QTRY_COMPARE_WITH_TIMEOUT(controller->activePaneId(), copyPaneId, 5000);
    QVERIFY(!copySession->views().isEmpty());
    auto *copyDisplay = copySession->views().first();

    // Exercise the transition race too: the keystroke is generated before the
    // copy-mode command reply. It must be held until mode state is known and
    // then discarded, never emitted as a second control-protocol command.
    controller->executePrefixCommand(QStringLiteral("copy-mode"));
    QTest::keyClick(copyDisplay, Qt::Key_F);
    QTRY_VERIFY_WITH_TIMEOUT(copySession->getSelectMode(), 10000);
    auto *modeBanner = copyDisplay->findChild<KMessageWidget *>(QStringLiteral("tmuxModeBanner"));
    QTRY_VERIFY_WITH_TIMEOUT(modeBanner && modeBanner->isVisible(), 5000);

    // In tmux's vi copy table, `f` opens an interactive jump prompt. If kmux
    // forwards it through its command-only control client, every later command
    // is consumed as prompt input and all panes appear to stop accepting keys.
    bool gatewayAnswered = false;
    controller->gateway()->sendCommand(TmuxCommand(QStringLiteral("display-message")).flag(QStringLiteral("-p")).arg(QStringLiteral("copy-mode-gateway-alive")),
                                       [&gatewayAnswered](bool success, const QString &response) {
                                           gatewayAnswered = success && response.trimmed() == QLatin1String("copy-mode-gateway-alive");
                                       });
    QTRY_VERIFY_WITH_TIMEOUT(gatewayAnswered, 5000);
    QVERIFY(copySession->getSelectMode());

    // Leaving the native view cancels the server-side mode with send-keys -X,
    // then resynchronizes the pane before ordinary pane input resumes.
    QTest::keyClick(copyDisplay, Qt::Key_Escape);
    QTRY_VERIFY_WITH_TIMEOUT(!copySession->getSelectMode(), 5000);

    QVERIFY(!inputSession->views().isEmpty());
    auto *inputDisplay = inputSession->views().first();
    QTest::keyClicks(inputDisplay, QStringLiteral("A"));
    QTest::keyClick(inputDisplay, Qt::Key_Return);
    QTRY_VERIFY_WITH_TIMEOUT(
        [&inputFile]() {
            QFile file(inputFile);
            return file.open(QIODevice::ReadOnly) && file.readAll().contains('A');
        }(),
        5000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTmuxPrefixCopyModeUsesNativeSelection()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("printf 'COPYMODE'; exec sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx, 40, 8);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixBindings().isEmpty(), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(controller->activePaneId() >= 0, 10000);
    Session *session = controller->sessionForPane(controller->activePaneId());
    QVERIFY(session);
    QTRY_VERIFY_WITH_TIMEOUT(session->getCurrentScreenLines().join(QLatin1Char('\n')).contains(QLatin1String("COPYMODE")), 10000);

    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QTest::keyClick(palette, Qt::Key_BracketLeft);
    QTRY_VERIFY_WITH_TIMEOUT(session->getSelectMode(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(attach.mw->findChild<TmuxPrefixPalette *>() == nullptr, 5000);

    // kmux's prefix binding is a local selection UI, not a hidden server mode
    // attached to the control client.
    QProcess paneMode;
    paneMode.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("display-message"),
                    QStringLiteral("-p"),
                    QStringLiteral("-t"),
                    QLatin1Char('%') + QString::number(controller->activePaneId()),
                    QStringLiteral("#{pane_mode}")});
    QVERIFY(paneMode.waitForFinished(5000));
    QCOMPARE(paneMode.exitCode(), 0);
    QCOMPARE(QString::fromUtf8(paneMode.readAllStandardOutput()).trimmed(), QString());

    QVERIFY(!session->views().isEmpty());
    auto *display = session->views().first();
    QTest::keyClick(display, Qt::Key_Home);
    QTest::keyClick(display, Qt::Key_V);
    QTest::keyClick(display, Qt::Key_End);
    const QString selectedText = display->screenWindow()->selectedText(Screen::PlainText);
    QVERIFY2(selectedText.contains(QLatin1String("COPYMODE")), qPrintable(QStringLiteral("native copy selection was: '%1'").arg(selectedText)));
    QTest::keyClick(display, Qt::Key_Y);
    QTRY_VERIFY_WITH_TIMEOUT(!session->getSelectMode(), 5000);
    QVERIFY(QApplication::clipboard()->text().contains(QLatin1String("COPYMODE")));

    delete attach.mw.data();
}

// An ordinary (non-control-mode) tmux client shares the server with kmux, but
// its prefix table belongs to that client alone. In particular, C-b w enters
// tree-mode in the ordinary client. tmux broadcasts %pane-mode-changed to all
// control clients, so kmux sees the transition too; it must not mistake that
// broadcast for a request to open its own native tree switcher. Escape in kmux
// must still close the pane's tree mode.
void TmuxIntegrationTest::testExternalTmuxChooseTreeEscapeClosesMode()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    const QString scriptPath = QStandardPaths::findExecutable(QStringLiteral("script"));
    if (scriptPath.isEmpty()) {
        QSKIP("script command not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx, 80, 23);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Give choose-tree more than one window to display.
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("new-window"),
                     QStringLiteral("-d"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    attach.mw->viewManager()->activeContainer()->setCurrentIndex(0, Qt::OtherFocusReason);

    // `script` supplies the pty required by a real interactive tmux attach.
    // Its stdin remains writable, letting the test type the same C-b w chord as
    // the external user rather than approximating it with a server command.
    QProcess ordinaryClient;
    ordinaryClient.start(scriptPath,
                         {QStringLiteral("-q"),
                          QStringLiteral("-c"),
                          QStringLiteral("stty cols 80 rows 24; TERM=xterm ") + tmuxPath + QStringLiteral(" -S ") + ctx.socketPath
                              + QStringLiteral(" attach -t ") + ctx.sessionName,
                          QStringLiteral("/dev/null")});
    QVERIFY(ordinaryClient.waitForStarted(5000));
    auto stopOrdinaryClient = qScopeGuard([&] {
        ordinaryClient.terminate();
        if (!ordinaryClient.waitForFinished(3000)) {
            ordinaryClient.kill();
            ordinaryClient.waitForFinished(3000);
        }
    });

    // Wait until tmux reports both kmux's control-mode client and the ordinary
    // pty client before typing the chord.
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            QProcess clients;
            clients.start(tmuxPath,
                          {QStringLiteral("-S"),
                           ctx.socketPath,
                           QStringLiteral("list-clients"),
                           QStringLiteral("-t"),
                           ctx.sessionName,
                           QStringLiteral("-F"),
                           QStringLiteral("#{client_control_mode}")});
            if (!clients.waitForFinished(3000) || clients.exitCode() != 0) {
                return false;
            }
            const QStringList modes = QString::fromUtf8(clients.readAllStandardOutput()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            return modes.contains(QStringLiteral("0")) && modes.contains(QStringLiteral("1"));
        }(),
        10000);

    QSignalSpy paneModeChanged(controller->gateway(), &TmuxGateway::paneModeChanged);
    QCOMPARE(ordinaryClient.write(QByteArray("\x02w", 2)), qint64(2));
    QVERIFY(ordinaryClient.waitForBytesWritten(3000));

    // Prove the external client's tree-mode transition reached kmux, then give
    // the asynchronous mode query enough time to settle.
    QTRY_VERIFY_WITH_TIMEOUT(paneModeChanged.count() >= 1, 5000);
    QTest::qWait(1000);
    QVERIFY2(attach.mw->findChildren<TmuxTreeSwitcher *>().isEmpty(), "an ordinary tmux client's choose-tree opened a kmux tree switcher");

    Session *session = controller->sessionForPane(controller->activePaneId());
    QVERIFY(session);
    QVERIFY(!session->views().isEmpty());
    TerminalDisplay *display = session->views().first();
    QTRY_VERIFY_WITH_TIMEOUT(display->isVisible(), 5000);
    auto *banner = display->findChild<KMessageWidget *>(QStringLiteral("tmuxModeBanner"));
    QTRY_VERIFY_WITH_TIMEOUT(banner && banner->isVisible(), 5000);
    QVERIFY(banner->text().contains(QStringLiteral("tmux tree-mode is active")));

    auto currentMode = [&]() {
        QProcess mode;
        mode.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("display-message"),
                    QStringLiteral("-p"),
                    QStringLiteral("-t"),
                    QLatin1Char('%') + QString::number(controller->activePaneId()),
                    QStringLiteral("#{pane_mode}")});
        if (!mode.waitForFinished(3000) || mode.exitCode() != 0) {
            return QStringLiteral("query failed");
        }
        return QString::fromUtf8(mode.readAllStandardOutput()).trimmed();
    };
    QCOMPARE(currentMode(), QStringLiteral("tree-mode"));
    QTest::keyClick(display, Qt::Key_Escape);
    QTRY_COMPARE_WITH_TIMEOUT(currentMode(), QString(), 3000);
    QTRY_VERIFY_WITH_TIMEOUT(!banner->isVisible(), 5000);

    delete attach.mw.data();
}

// Keep the Esc leak independent from the external-tree-mode regression above:
// this test deliberately opens kmux's native switcher locally, then has a real
// ordinary tmux client change the shared active window. That notification moves
// keyboard focus to the newly active TerminalDisplay behind the still-visible
// drawer. Esc must close the drawer and must never be delivered to the raw TUI.
void TmuxIntegrationTest::testTreeSwitcherEscapeAfterExternalWindowSwitchDoesNotReachPane()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    const QString scriptPath = QStandardPaths::findExecutable(QStringLiteral("script"));
    if (scriptPath.isEmpty()) {
        QSKIP("script command not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx, 80, 23);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Window 1 hosts a raw-mode, alternate-screen app. Every byte delivered to
    // its tty is recorded immediately, which makes a leaked Escape observable
    // as exactly 0x1b without needing a newline or relying on screen contents.
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("new-window"),
                     QStringLiteral("-d"),
                     QStringLiteral("-P"),
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_id}"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("bash --norc --noprofile")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);
    const QString tuiPaneToken = QString::fromUtf8(newWindow.readAllStandardOutput()).trimmed();
    QVERIFY(tuiPaneToken.startsWith(QLatin1Char('%')));
    bool paneIdOk = false;
    const int tuiPaneId = tuiPaneToken.mid(1).toInt(&paneIdOk);
    QVERIFY(paneIdOk);

    const QString outFile = m_tmuxTmpDir.path() + QStringLiteral("/tree-switcher-escape.bin");
    QProcess startTui;
    startTui.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    tuiPaneToken,
                    QStringLiteral("stty raw -echo; printf '\\033[?1049h'; exec cat > %1").arg(outFile),
                    QStringLiteral("Enter")});
    QVERIFY(startTui.waitForFinished(5000));
    QCOMPARE(startTui.exitCode(), 0);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(outFile), 5000);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(controller->windowCount() >= 2 && controller->sessionForPane(tuiPaneId) != nullptr, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixShortcut().isEmpty() && !controller->prefixBindings().isEmpty(), 10000);

    QProcess ordinaryClient;
    ordinaryClient.start(scriptPath,
                         {QStringLiteral("-q"),
                          QStringLiteral("-c"),
                          QStringLiteral("stty cols 80 rows 24; TERM=xterm ") + tmuxPath + QStringLiteral(" -S ") + ctx.socketPath
                              + QStringLiteral(" attach -t ") + ctx.sessionName,
                          QStringLiteral("/dev/null")});
    QVERIFY(ordinaryClient.waitForStarted(5000));
    auto stopOrdinaryClient = qScopeGuard([&] {
        ordinaryClient.terminate();
        if (!ordinaryClient.waitForFinished(3000)) {
            ordinaryClient.kill();
            ordinaryClient.waitForFinished(3000);
        }
    });
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            QProcess clients;
            clients.start(tmuxPath,
                          {QStringLiteral("-S"),
                           ctx.socketPath,
                           QStringLiteral("list-clients"),
                           QStringLiteral("-t"),
                           ctx.sessionName,
                           QStringLiteral("-F"),
                           QStringLiteral("#{client_control_mode}")});
            if (!clients.waitForFinished(3000) || clients.exitCode() != 0) {
                return false;
            }
            const QStringList modes = QString::fromUtf8(clients.readAllStandardOutput()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            return modes.contains(QStringLiteral("0")) && modes.contains(QStringLiteral("1"));
        }(),
        10000);

    // Open kmux's own window chooser through its real prefix-palette path.
    QTest::keyClick(attach.mw, Qt::Key_B, Qt::ControlModifier);
    TmuxPrefixPalette *palette = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((palette = attach.mw->findChild<TmuxPrefixPalette *>()) != nullptr, 5000);
    QTest::keyClick(palette, Qt::Key_W);
    TmuxTreeSwitcher *switcher = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((switcher = attach.mw->findChild<TmuxTreeSwitcher *>()) != nullptr, 5000);
    QPointer<TmuxTreeSwitcher> switcherGuard(switcher);

    // The ordinary client now performs C-b n. kmux follows the shared session's
    // active window and focuses window 1's TUI behind the still-visible drawer.
    QCOMPARE(ordinaryClient.write(QByteArray("\x02n", 2)), qint64(2));
    QVERIFY(ordinaryClient.waitForBytesWritten(3000));
    QTRY_COMPARE_WITH_TIMEOUT(controller->activePaneId(), tuiPaneId, 10000);
    Session *tuiSession = controller->sessionForPane(tuiPaneId);
    QVERIFY(tuiSession);
    QVERIFY(!tuiSession->views().isEmpty());
    auto *tuiDisplay = qobject_cast<TerminalDisplay *>(tuiSession->views().first());
    QVERIFY(tuiDisplay);
    QTRY_COMPARE_WITH_TIMEOUT(QApplication::focusWidget(), static_cast<QWidget *>(tuiDisplay), 5000);
    QVERIFY(switcherGuard && switcherGuard->isVisible());

    // Route Esc as Qt does now that the pane owns focus. A correct drawer-level
    // capture consumes it and closes the drawer; the raw TUI file remains empty.
    QTest::keyClick(tuiDisplay, Qt::Key_Escape);
    QTest::qWait(500);
    QFile capturedInput(outFile);
    QVERIFY(capturedInput.open(QIODevice::ReadOnly));
    QCOMPARE(capturedInput.readAll(), QByteArray());
    QTRY_VERIFY_WITH_TIMEOUT(!switcherGuard, 5000);

    delete attach.mw.data();
}

// End-to-end: a silently hung control link (ssh that stops forwarding bytes but
// keeps the fd open) is invisible at the process level — no EOF, so the bridge's
// process-exit teardown never fires. The gateway's command-timeout detector is
// the only signal.
//
// We reproduce a stalled transport faithfully via the --rsh hook. The wrapper
// runs the real tmux but pipes its stdout through a `cat` relay whose PID it
// records: `tmux … | cat`. The relay's stdout is kmux's read socket, so kmux's
// commands still reach tmux and tmux still replies into the pipe — but SIGSTOP'd,
// the relay stops forwarding those replies. kmux sees silence with the fd open:
// exactly a frozen ssh. After the command timeout the gateway emits
// unresponsive() and kmux shows the inline banner; SIGCONT resumes the relay,
// buffered replies flush, and responsive() clears the banner.
void TmuxIntegrationTest::testRshSilentHangShowsUnresponsiveBanner()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    const QString killPath = QStandardPaths::findExecutable(QStringLiteral("kill"));
    if (killPath.isEmpty()) {
        QSKIP("kill(1) not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // rsh wrapper: run tmux with its stdout piped through a `cat` relay. The
    // relay subshell records its own PID ($BASHPID, not $$, which inside a pipe
    // subshell is still the parent shell) then exec's cat so that PID *is* the
    // relay. Freezing it stalls tmux→kmux delivery while leaving the fd open and
    // kmux→tmux writes flowing — a faithful silent transport hang.
    const QString pidFile = m_tmuxTmpDir.path() + QStringLiteral("/relay.pid");
    const QString wrapper = m_tmuxTmpDir.path() + QStringLiteral("/hang-rsh.sh");
    {
        QFile f(wrapper);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("#!/bin/bash\n\"$@\" | { echo $BASHPID > \"");
        f.write(pidFile.toUtf8());
        f.write("\"; exec cat; }\n");
        f.close();
    }
    QVERIFY(QFile::setPermissions(wrapper,
                                  QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

    auto *mw = new MainWindow();
    QPointer<MainWindow> mwGuard(mw);
    auto *bridge = new TmuxProcessBridge(mw->viewManager(), mw);
    QVERIFY(bridge->start(tmuxPath,
                          {QStringLiteral("-S"), ctx.socketPath},
                          {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), ctx.sessionName},
                          {wrapper}));

    auto *container = mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_VERIFY_WITH_TIMEOUT(container->count() >= 1, 10000);

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(mw->viewManager()->sessions().first());
    QVERIFY(controller);
    TmuxGateway *gateway = controller->gateway();
    QVERIFY(gateway);

    // Short timeout so the test doesn't wait the full 5s production default.
    gateway->setCommandTimeoutMs(600);

    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(pidFile), 10000);
    qint64 relayPid = 0;
    {
        QFile f(pidFile);
        QVERIFY(f.open(QIODevice::ReadOnly));
        relayPid = QString::fromUtf8(f.readAll()).trimmed().toLongLong();
    }
    QVERIFY2(relayPid > 0, "rsh wrapper didn't record a relay PID");

    QSignalSpy unspy(gateway, &TmuxGateway::unresponsive);
    QSignalSpy respy(gateway, &TmuxGateway::responsive);
    QVERIFY(unspy.isValid() && respy.isValid());

    // Freeze the relay: tmux's replies pile up in the pipe but never reach kmux.
    QCOMPARE(QProcess::execute(killPath, {QStringLiteral("-STOP"), QString::number(relayPid)}), 0);

    // The detector arms on the next outstanding command. kmux's own periodic
    // pane-title refresh (~2s) would trigger it, but nudge it for speed and
    // determinism. Assert on count() via QTRY_VERIFY rather than
    // QSignalSpy::wait(): unresponsive() may fire while an earlier QTRY loop is
    // already spinning the event loop, which a later wait() would miss.
    gateway->sendCommand(TmuxCommand(QStringLiteral("display-message")));
    QTRY_VERIFY_WITH_TIMEOUT(unspy.count() >= 1, 5000);

    // The inline banner must be up on the pane (same KMessageWidget mechanism as
    // the read-only banner).
    // isVisibleTo(view), not isVisible(): the test never maps the MainWindow, so
    // isVisible() (which requires the whole top-level to be shown) is always
    // false. isVisibleTo(parent) reports whether the banner would be visible if
    // its parent were shown — i.e. that animatedShow() ran — which is what we
    // care about.
    Session *paneSession = mw->viewManager()->sessions().first();
    QVERIFY(!paneSession->views().isEmpty());
    TerminalDisplay *view = paneSession->views().first();
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *banner = view->findChild<KMessageWidget *>(QStringLiteral("tmuxUnresponsiveBanner"));
            return banner != nullptr && banner->isVisibleTo(view);
        }(),
        5000);

    // Resume the relay: the buffered replies flush through to kmux. Any line is
    // proof of life → responsive() → banner hides.
    QCOMPARE(QProcess::execute(killPath, {QStringLiteral("-CONT"), QString::number(relayPid)}), 0);

    QTRY_VERIFY_WITH_TIMEOUT(respy.count() >= 1, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *banner = view->findChild<KMessageWidget *>(QStringLiteral("tmuxUnresponsiveBanner"));
            return banner == nullptr || !banner->isVisibleTo(view);
        }(),
        5000);

    const auto allSessions = mw->viewManager()->sessions();
    for (Session *s : allSessions) {
        s->closeInNormalWay();
    }
    QTRY_VERIFY_WITH_TIMEOUT(!mwGuard, 10000);
    delete mwGuard.data();
}

namespace
{
// Helper: set up a tmux session with 2 windows: window 0 has 2 panes (split),
// window 1 has 1 pane. Returns attached kmux and controller, plus the pane IDs.
struct TreeSwitcherFixture {
    QString tmuxPath;
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::AttachResult attach;
    TmuxController *controller = nullptr;
    int w0pane0Id = -1;
    int w0pane1Id = -1;
    int w1pane0Id = -1;
    int w0WindowId = -1;
    int w1WindowId = -1;
};

void setupTreeSwitcherFixture(TreeSwitcherFixture &f, const QString &tmuxTmpDirPath)
{
    f.tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        f.tmuxPath,
        tmuxTmpDirPath,
        f.ctx);
    // Add a second window with 1 pane
    QProcess newWindow;
    newWindow.start(
        f.tmuxPath,
        {QStringLiteral("-S"), f.ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), f.ctx.sessionName, QStringLiteral("sleep 60")});
    newWindow.waitForFinished(5000);

    // new-window leaves the new window focused; switch back to the 2-pane window
    // so tests have a predictable "active pane is in w0" starting state.
    QProcess selectWindow;
    selectWindow.start(
        f.tmuxPath,
        {QStringLiteral("-S"), f.ctx.socketPath, QStringLiteral("select-window"), QStringLiteral("-t"), QStringLiteral("%1:0").arg(f.ctx.sessionName)});
    selectWindow.waitForFinished(5000);

    TmuxTestFixture::attachKonsole(f.tmuxPath, f.ctx, f.attach);
    f.attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(f.attach.mw));

    // Wait for 2 tabs
    auto *container = f.attach.mw->viewManager()->activeContainer();
    QTRY_VERIFY_WITH_TIMEOUT(container && container->count() >= 2, 10000);

    f.controller = TmuxControllerRegistry::instance()->controllerForSession(f.attach.mw->viewManager()->sessions().first());

    // Wait for active pane to be known
    QTRY_VERIFY_WITH_TIMEOUT(f.controller && f.controller->activePaneId() >= 0, 10000);

    // Identify windows: 2-pane window is w0, 1-pane is w1
    const auto &windowTabs = f.controller->windowToTabIndex();
    for (auto it = windowTabs.constBegin(); it != windowTabs.constEnd(); ++it) {
        int cnt = f.controller->paneCountForWindow(it.key());
        if (cnt == 2)
            f.w0WindowId = it.key();
        else if (cnt == 1)
            f.w1WindowId = it.key();
    }

    QList<int> w0Panes = f.controller->panesForWindow(f.w0WindowId);
    QList<int> w1Panes = f.controller->panesForWindow(f.w1WindowId);
    if (w0Panes.size() == 2) {
        f.w0pane0Id = w0Panes[0];
        f.w0pane1Id = w0Panes[1];
    }
    if (w1Panes.size() == 1) {
        f.w1pane0Id = w1Panes[0];
    }
}

// Walk the tree (including proxy) to find the QModelIndex for a pane ID.
QModelIndex findPaneIndex(QAbstractItemModel *model, int paneId)
{
    std::function<QModelIndex(const QModelIndex &)> walk = [&](const QModelIndex &parent) -> QModelIndex {
        int rows = model->rowCount(parent);
        for (int i = 0; i < rows; ++i) {
            QModelIndex idx = model->index(i, 0, parent);
            if (idx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::PaneNode && idx.data(TmuxTreeModel::IdRole).toInt() == paneId) {
                return idx;
            }
            QModelIndex child = walk(idx);
            if (child.isValid())
                return child;
        }
        return {};
    };
    return walk({});
}

QModelIndex findWindowIndex(QAbstractItemModel *model, int windowId)
{
    std::function<QModelIndex(const QModelIndex &)> walk = [&](const QModelIndex &parent) -> QModelIndex {
        int rows = model->rowCount(parent);
        for (int i = 0; i < rows; ++i) {
            QModelIndex idx = model->index(i, 0, parent);
            if (idx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::WindowNode && idx.data(TmuxTreeModel::IdRole).toInt() == windowId) {
                return idx;
            }
            QModelIndex child = walk(idx);
            if (child.isValid())
                return child;
        }
        return {};
    };
    return walk({});
}
} // anonymous namespace

void TmuxIntegrationTest::testTreeSwitcherActivePreselected()
{
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    int activePane = f.controller->activePaneId();
    QVERIFY(activePane >= 0);

    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    // Wait for the async queryTree response to populate the model
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);

    // The currently-selected row in the tree should map to the active pane
    QModelIndex current = switcher->treeView()->currentIndex();
    QVERIFY(current.isValid());
    QCOMPARE(current.data(TmuxTreeModel::NodeTypeRole).toInt(), int(TmuxTreeModel::PaneNode));
    QCOMPARE(current.data(TmuxTreeModel::IdRole).toInt(), activePane);

    delete switcher;
    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherSwitchesPaneSameWindow()
{
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    int activePane = f.controller->activePaneId();
    QVERIFY(activePane == f.w0pane0Id || activePane == f.w0pane1Id);
    int targetPane = (activePane == f.w0pane0Id) ? f.w0pane1Id : f.w0pane0Id;

    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    // Wait for the async queryTree response to populate the model
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);

    // Find and select the sibling pane
    QAbstractItemModel *model = switcher->treeView()->model();
    QModelIndex targetIdx = findPaneIndex(model, targetPane);
    QVERIFY(targetIdx.isValid());
    switcher->treeView()->setCurrentIndex(targetIdx);

    switcher->activateCurrent();

    // activePaneId should update to the target pane
    QTRY_COMPARE_WITH_TIMEOUT(f.controller->activePaneId(), targetPane, 10000);

    // The target pane's terminal display should have keyboard focus
    Session *targetSession = f.controller->sessionForPane(targetPane);
    QVERIFY(targetSession);
    QVERIFY(!targetSession->views().isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(targetSession->views().first()->hasFocus(), 10000);

    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherSwitchesPaneDifferentWindow()
{
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    // Active pane is in w0; switch to the pane in w1
    int initialActivePane = f.controller->activePaneId();
    QVERIFY(initialActivePane != f.w1pane0Id);

    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    // Wait for the async queryTree response to populate the model
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);

    QAbstractItemModel *model = switcher->treeView()->model();
    QModelIndex targetIdx = findPaneIndex(model, f.w1pane0Id);
    QVERIFY(targetIdx.isValid());
    switcher->treeView()->setCurrentIndex(targetIdx);

    switcher->activateCurrent();

    // activePaneId should update to w1's pane AND the active tab should change
    QTRY_COMPARE_WITH_TIMEOUT(f.controller->activePaneId(), f.w1pane0Id, 10000);

    auto *container = f.attach.mw->viewManager()->activeContainer();
    int expectedTabIndex = f.controller->windowToTabIndex().value(f.w1WindowId);
    QTRY_COMPARE_WITH_TIMEOUT(container->currentIndex(), expectedTabIndex, 10000);

    // The target pane's terminal display should have keyboard focus
    Session *targetSession = f.controller->sessionForPane(f.w1pane0Id);
    QVERIFY(targetSession);
    QVERIFY(!targetSession->views().isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(targetSession->views().first()->hasFocus(), 10000);

    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherSwitchesWindow()
{
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    // Active is in w0; pick the w1 window node
    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    // Wait for the async queryTree response to populate the model
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);

    QAbstractItemModel *model = switcher->treeView()->model();
    QModelIndex targetIdx = findWindowIndex(model, f.w1WindowId);
    QVERIFY(targetIdx.isValid());
    switcher->treeView()->setCurrentIndex(targetIdx);

    switcher->activateCurrent();

    // Active tab should become w1's tab
    auto *container = f.attach.mw->viewManager()->activeContainer();
    int expectedTabIndex = f.controller->windowToTabIndex().value(f.w1WindowId);
    QTRY_COMPARE_WITH_TIMEOUT(container->currentIndex(), expectedTabIndex, 10000);

    // The active pane's terminal display in the now-active window should have focus
    QTRY_COMPARE_WITH_TIMEOUT(f.controller->activePaneId(), f.w1pane0Id, 10000);
    Session *targetSession = f.controller->sessionForPane(f.w1pane0Id);
    QVERIFY(targetSession);
    QVERIFY(!targetSession->views().isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(targetSession->views().first()->hasFocus(), 10000);

    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherEscapeClosesNoChange()
{
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    int initialActivePane = f.controller->activePaneId();
    auto *container = f.attach.mw->viewManager()->activeContainer();
    int initialTabIndex = container->currentIndex();

    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    // Wait for the async queryTree response to populate the model
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);
    QPointer<TmuxTreeSwitcher> guard(switcher);

    QTest::keyClick(switcher, Qt::Key_Escape);

    // Switcher should go away
    QTRY_VERIFY_WITH_TIMEOUT(!guard, 5000);

    // No changes to active pane or active tab
    QCOMPARE(f.controller->activePaneId(), initialActivePane);
    QCOMPARE(container->currentIndex(), initialTabIndex);

    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherFuzzyFilter()
{
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    // Rename w1 to a searchable name via tmux
    QProcess rename;
    rename.start(f.tmuxPath,
                 {QStringLiteral("-S"),
                  f.ctx.socketPath,
                  QStringLiteral("rename-window"),
                  QStringLiteral("-t"),
                  QStringLiteral("%1:1").arg(f.ctx.sessionName),
                  QStringLiteral("xyzzy-unique")});
    QVERIFY(rename.waitForFinished(5000));

    // Wait for tmux to register the rename so the subsequent queryTree
    // (driven by the switcher) sees the new name. Tab text isn't driven
    // by the tmux window name anymore, so we ask tmux directly.
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            QProcess listProc;
            listProc.start(f.tmuxPath,
                           {QStringLiteral("-S"),
                            f.ctx.socketPath,
                            QStringLiteral("display-message"),
                            QStringLiteral("-p"),
                            QStringLiteral("-t"),
                            QStringLiteral("%1:1").arg(f.ctx.sessionName),
                            QStringLiteral("#{window_name}")});
            if (!listProc.waitForFinished(2000)) {
                return false;
            }
            const QString out = QString::fromUtf8(listProc.readAllStandardOutput()).trimmed();
            return out == QStringLiteral("xyzzy-unique");
        }(),
        5000);

    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    // Wait for the async queryTree response to populate the model
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);

    // Type the filter
    QLineEdit *input = switcher->findChild<QLineEdit *>();
    QVERIFY(input);
    input->setText(QStringLiteral("xyzzy"));

    // After filtering, the only matching window should be xyzzy-unique (w1)
    // Walk the filtered model and assert only w1 appears at the window level.
    QAbstractItemModel *filteredModel = switcher->treeView()->model();
    // top-level = sessions; session has windows; verify xyzzy window matched
    bool found = false;
    std::function<void(const QModelIndex &)> walk = [&](const QModelIndex &parent) {
        for (int i = 0; i < filteredModel->rowCount(parent); ++i) {
            QModelIndex idx = filteredModel->index(i, 0, parent);
            if (idx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::WindowNode && idx.data(TmuxTreeModel::IdRole).toInt() == f.w1WindowId) {
                found = true;
            }
            walk(idx);
        }
    };
    walk({});
    QVERIFY2(found, "xyzzy-unique window should pass the fuzzy filter");

    // w0 window (no matching name) should NOT appear in the filtered result
    // (unless one of its panes has "xyzzy" in its title, which we didn't set)
    bool w0Present = false;
    std::function<void(const QModelIndex &)> walk2 = [&](const QModelIndex &parent) {
        for (int i = 0; i < filteredModel->rowCount(parent); ++i) {
            QModelIndex idx = filteredModel->index(i, 0, parent);
            if (idx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::WindowNode && idx.data(TmuxTreeModel::IdRole).toInt() == f.w0WindowId) {
                w0Present = true;
            }
            walk2(idx);
        }
    };
    walk2({});
    QVERIFY2(!w0Present, "w0 window should be filtered out");

    delete switcher;
    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherSwitchesSession()
{
    // Create a tmux server with 2 sessions. Attach kmux to session A.
    // Use the tree switcher to select a pane in session B; after the switch,
    // kmux should be attached to session B.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctxA;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctxA);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctxA);
    });

    // Create session B on the same socket (same server)
    const QString sessionBName = ctxA.sessionName + QStringLiteral("-B");
    QProcess newSessionB;
    newSessionB.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctxA.socketPath,
                       QStringLiteral("new-session"),
                       QStringLiteral("-d"),
                       QStringLiteral("-s"),
                       sessionBName,
                       QStringLiteral("sleep 60")});
    QVERIFY(newSessionB.waitForFinished(5000));
    QCOMPARE(newSessionB.exitCode(), 0);

    auto cleanupB = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctxA.socketPath, QStringLiteral("kill-session"), QStringLiteral("-t"), sessionBName});
        kill.waitForFinished(5000);
    });

    // Attach to session A
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctxA, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(controller->activePaneId() >= 0, 10000);

    int initialSessionId = controller->sessionId();
    QVERIFY(initialSessionId >= 0);

    // Open the tree switcher and find session B
    auto *switcher = new TmuxTreeSwitcher(attach.mw->viewManager(), controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    // Wait for queryTree to return both sessions
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 2, 10000);

    // Find session B's index (any non-current session)
    QAbstractItemModel *model = switcher->treeView()->model();
    QModelIndex sessionBIdx;
    for (int i = 0; i < model->rowCount(); ++i) {
        QModelIndex idx = model->index(i, 0);
        if (idx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::SessionNode && idx.data(TmuxTreeModel::IdRole).toInt() != initialSessionId) {
            sessionBIdx = idx;
            break;
        }
    }
    QVERIFY2(sessionBIdx.isValid(), "Session B should appear in the tree");

    int sessionBId = sessionBIdx.data(TmuxTreeModel::IdRole).toInt();

    switcher->treeView()->setCurrentIndex(sessionBIdx);
    switcher->activateCurrent();

    // After switch-client, tmux sends %session-changed and the controller
    // updates _sessionId. Wait for that.
    QTRY_COMPARE_WITH_TIMEOUT(controller->sessionId(), sessionBId, 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherSwitchesSessionWithTwoPanes()
{
    // Session A has 1 pane, session B has 2 panes. After switching via the
    // tree switcher, the active window of the controller should contain 2 panes.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctxA;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctxA);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctxA);
    });

    // Create session B on the same socket with a first pane
    const QString sessionBName = ctxA.sessionName + QStringLiteral("-B");
    QProcess newSessionB;
    newSessionB.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctxA.socketPath,
                       QStringLiteral("new-session"),
                       QStringLiteral("-d"),
                       QStringLiteral("-s"),
                       sessionBName,
                       QStringLiteral("sleep 60")});
    QVERIFY(newSessionB.waitForFinished(5000));
    QCOMPARE(newSessionB.exitCode(), 0);

    auto cleanupB = qScopeGuard([&] {
        QProcess kill;
        kill.start(tmuxPath, {QStringLiteral("-S"), ctxA.socketPath, QStringLiteral("kill-session"), QStringLiteral("-t"), sessionBName});
        kill.waitForFinished(5000);
    });

    // Split session B's window to get a second pane
    QProcess splitB;
    splitB.start(tmuxPath,
                 {QStringLiteral("-S"),
                  ctxA.socketPath,
                  QStringLiteral("split-window"),
                  QStringLiteral("-t"),
                  sessionBName + QStringLiteral(":0"),
                  QStringLiteral("sleep 60")});
    QVERIFY(splitB.waitForFinished(5000));
    QCOMPARE(splitB.exitCode(), 0);

    // Attach to session A
    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctxA, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(controller->activePaneId() >= 0, 10000);

    int initialSessionId = controller->sessionId();
    QVERIFY(initialSessionId >= 0);

    // Sanity: session A has 1 pane in its active window
    int initialWindowId = controller->windowIdForPane(controller->activePaneId());
    QCOMPARE(controller->paneCountForWindow(initialWindowId), 1);

    // Open the tree switcher and find session B
    auto *switcher = new TmuxTreeSwitcher(attach.mw->viewManager(), controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 2, 10000);

    QAbstractItemModel *model = switcher->treeView()->model();
    QModelIndex sessionBIdx;
    for (int i = 0; i < model->rowCount(); ++i) {
        QModelIndex idx = model->index(i, 0);
        if (idx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::SessionNode && idx.data(TmuxTreeModel::IdRole).toInt() != initialSessionId) {
            sessionBIdx = idx;
            break;
        }
    }
    QVERIFY2(sessionBIdx.isValid(), "Session B should appear in the tree");

    int sessionBId = sessionBIdx.data(TmuxTreeModel::IdRole).toInt();

    switcher->treeView()->setCurrentIndex(sessionBIdx);
    switcher->activateCurrent();

    // Wait for the session switch to land
    QTRY_COMPARE_WITH_TIMEOUT(controller->sessionId(), sessionBId, 10000);

    // After the switch, the controller's window map should reflect session B:
    // exactly one window, containing 2 panes.
    QTRY_VERIFY_WITH_TIMEOUT(controller->windowCount() == 1, 10000);
    const auto &windowTabs = controller->windowToTabIndex();
    QVERIFY(!windowTabs.isEmpty());
    int bWindowId = windowTabs.firstKey();
    QTRY_COMPARE_WITH_TIMEOUT(controller->paneCountForWindow(bWindowId), 2, 10000);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherStaleSessionIsNoop()
{
    // If the user selects a session that has since been killed on the
    // server (race condition), switch-client should fail gracefully and
    // kmux should remain attached to the current session.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctxA;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctxA);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctxA);
    });

    const QString sessionBName = ctxA.sessionName + QStringLiteral("-stale");
    QProcess newSessionB;
    newSessionB.start(tmuxPath,
                      {QStringLiteral("-S"),
                       ctxA.socketPath,
                       QStringLiteral("new-session"),
                       QStringLiteral("-d"),
                       QStringLiteral("-s"),
                       sessionBName,
                       QStringLiteral("sleep 60")});
    QVERIFY(newSessionB.waitForFinished(5000));
    QCOMPARE(newSessionB.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctxA, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(controller);
    QTRY_VERIFY_WITH_TIMEOUT(controller->activePaneId() >= 0, 10000);

    int initialSessionId = controller->sessionId();

    auto *switcher = new TmuxTreeSwitcher(attach.mw->viewManager(), controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 2, 10000);

    // Find the other session's index BEFORE killing it — this snapshots the tree
    QAbstractItemModel *model = switcher->treeView()->model();
    QModelIndex staleIdx;
    int staleSessionId = -1;
    for (int i = 0; i < model->rowCount(); ++i) {
        QModelIndex idx = model->index(i, 0);
        int id = idx.data(TmuxTreeModel::IdRole).toInt();
        if (idx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::SessionNode && id != initialSessionId) {
            staleIdx = idx;
            staleSessionId = id;
            break;
        }
    }
    QVERIFY(staleIdx.isValid());
    QVERIFY(staleSessionId >= 0);

    // Kill session B behind the switcher's back
    QProcess kill;
    kill.start(tmuxPath, {QStringLiteral("-S"), ctxA.socketPath, QStringLiteral("kill-session"), QStringLiteral("-t"), sessionBName});
    QVERIFY(kill.waitForFinished(5000));
    QCOMPARE(kill.exitCode(), 0);

    // Activate the stale selection — switch-client will fail silently
    switcher->treeView()->setCurrentIndex(staleIdx);
    switcher->activateCurrent();

    // Give tmux a moment to process (and not) the switch
    QTest::qWait(500);

    // Still attached to the original session
    QCOMPARE(controller->sessionId(), initialSessionId);

    delete attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherActivatePaneAlreadyActiveIsNoop()
{
    // Activating the pane that is already active must not change active pane
    // or active tab — it should just dismiss the switcher.
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    const int activePane = f.controller->activePaneId();
    auto *container = f.attach.mw->viewManager()->activeContainer();
    const int initialTabIndex = container->currentIndex();

    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);

    QModelIndex selfIdx = findPaneIndex(switcher->treeView()->model(), activePane);
    QVERIFY(selfIdx.isValid());
    switcher->treeView()->setCurrentIndex(selfIdx);
    switcher->activateCurrent();

    QTest::qWait(500);
    QCOMPARE(f.controller->activePaneId(), activePane);
    QCOMPARE(container->currentIndex(), initialTabIndex);

    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherActivateCurrentWindowIsNoop()
{
    // Activating the window node that already hosts the active pane must
    // leave active pane and tab unchanged.
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    const int activePane = f.controller->activePaneId();
    const int activeWindow = f.w0WindowId; // fixture starts with active pane in w0
    auto *container = f.attach.mw->viewManager()->activeContainer();
    const int initialTabIndex = container->currentIndex();

    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);

    QModelIndex winIdx = findWindowIndex(switcher->treeView()->model(), activeWindow);
    QVERIFY(winIdx.isValid());
    switcher->treeView()->setCurrentIndex(winIdx);
    switcher->activateCurrent();

    QTest::qWait(500);
    QCOMPARE(f.controller->activePaneId(), activePane);
    QCOMPARE(container->currentIndex(), initialTabIndex);

    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testTreeSwitcherActivateCurrentSessionIsNoop()
{
    // Activating the session node we're already attached to must not issue
    // a switch-client and must leave active pane/tab/session untouched.
    TreeSwitcherFixture f;
    setupTreeSwitcherFixture(f, m_tmuxTmpDir.path());
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(f.tmuxPath, f.ctx);
    });

    const int activePane = f.controller->activePaneId();
    const int initialSessionId = f.controller->sessionId();
    auto *container = f.attach.mw->viewManager()->activeContainer();
    const int initialTabIndex = container->currentIndex();

    auto *switcher = new TmuxTreeSwitcher(f.attach.mw->viewManager(), f.controller);
    QVERIFY(QTest::qWaitForWindowExposed(switcher));
    QTRY_VERIFY_WITH_TIMEOUT(switcher->treeView()->model()->rowCount() >= 1, 5000);

    QAbstractItemModel *model = switcher->treeView()->model();
    QModelIndex sessionIdx;
    for (int i = 0; i < model->rowCount(); ++i) {
        QModelIndex idx = model->index(i, 0);
        if (idx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::SessionNode && idx.data(TmuxTreeModel::IdRole).toInt() == initialSessionId) {
            sessionIdx = idx;
            break;
        }
    }
    QVERIFY(sessionIdx.isValid());
    switcher->treeView()->setCurrentIndex(sessionIdx);
    switcher->activateCurrent();

    QTest::qWait(500);
    QCOMPARE(f.controller->sessionId(), initialSessionId);
    QCOMPARE(f.controller->activePaneId(), activePane);
    QCOMPARE(container->currentIndex(), initialTabIndex);

    delete f.attach.mw.data();
}

void TmuxIntegrationTest::testClosePaneFromSessionControllerConfirmed()
{
    // Closing a single pane in a multi-pane window via SessionController::closeSession
    // should show a confirmation dialog. Preset "don't ask again" = PrimaryAction
    // so the close proceeds without blocking the test.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto *container = attach.mw->viewManager()->activeContainer();
    ViewSplitter *paneSplitter = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            for (int i = 0; i < container->count(); ++i) {
                auto *splitter = container->viewSplitterAt(i);
                if (splitter && splitter->findChildren<TerminalDisplay *>().size() == 2) {
                    paneSplitter = splitter;
                    return true;
                }
            }
            return false;
        }(),
        10000);

    // Preset "don't ask again" to Close Pane (PrimaryAction)
    KMessageBox::saveDontShowAgainTwoActions(QStringLiteral("ConfirmCloseTmuxPane"), KMessageBox::PrimaryAction);

    // Close one of the panes via its SessionController
    auto terminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(terminals.size(), 2);
    auto *controller = terminals.first()->sessionController();
    QVERIFY(controller);
    controller->closeSession();

    // Pane count should drop to 1 (single pane remaining, the window is not closed)
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            auto *c = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
            if (!c || c->count() != 1)
                return false;
            auto *s = c->viewSplitterAt(0);
            return s && s->findChildren<TerminalDisplay *>().size() == 1;
        }(),
        10000);

    // Reset the setting so other tests aren't affected
    KMessageBox::enableAllMessages();

    delete attach.mw.data();
}

void TmuxIntegrationTest::testClosePaneFromSessionControllerCancelled()
{
    // When "don't ask again" = SecondaryAction (Cancel), closeSession should
    // do nothing — the pane stays.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupTmuxSession(
        TmuxTestFixture::horizontal({TmuxTestFixture::pane(QStringLiteral("sleep 60")), TmuxTestFixture::pane(QStringLiteral("sleep 60"))}),
        tmuxPath,
        m_tmuxTmpDir.path(),
        ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto *container = attach.mw->viewManager()->activeContainer();
    ViewSplitter *paneSplitter = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            for (int i = 0; i < container->count(); ++i) {
                auto *splitter = container->viewSplitterAt(i);
                if (splitter && splitter->findChildren<TerminalDisplay *>().size() == 2) {
                    paneSplitter = splitter;
                    return true;
                }
            }
            return false;
        }(),
        10000);

    // Preset "don't ask again" = Cancel (SecondaryAction)
    KMessageBox::saveDontShowAgainTwoActions(QStringLiteral("ConfirmCloseTmuxPane"), KMessageBox::SecondaryAction);

    auto terminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(terminals.size(), 2);
    auto *sc = terminals.first()->sessionController();
    sc->closeSession();

    // Give async tmux work a moment to potentially produce layout changes
    QTest::qWait(500);

    // Still 2 panes — close was cancelled
    QCOMPARE(paneSplitter->findChildren<TerminalDisplay *>().size(), 2);

    KMessageBox::enableAllMessages();

    delete attach.mw.data();
}

void TmuxIntegrationTest::testCloseTabFromContainerConfirmed()
{
    // When the user clicks the X on a tab (closeTerminalTab path) or uses Ctrl+W,
    // a confirmation dialog appears. Preset "don't ask again" so the close proceeds.
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    // Add a second tmux window so we have 2 tabs — closing one shouldn't tear down kmux
    QProcess newWindow;
    newWindow.start(tmuxPath,
                    {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("sleep 60")});
    QVERIFY(newWindow.waitForFinished(5000));
    QCOMPARE(newWindow.exitCode(), 0);

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    auto *container = attach.mw->viewManager()->activeContainer();
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 2, 10000);

    // Preset "don't ask again" to Close Tab (PrimaryAction)
    KMessageBox::saveDontShowAgainTwoActions(QStringLiteral("ConfirmCloseTmuxWindow"), KMessageBox::PrimaryAction);

    // Trigger tab close via the tab bar's tabCloseRequested signal —
    // this is what clicking the X invokes.
    QTabBar *tabBar = container->tabBar();
    QVERIFY(tabBar);
    QMetaObject::invokeMethod(tabBar, "tabCloseRequested", Qt::DirectConnection, Q_ARG(int, 0));

    // One tab should be gone
    QTRY_COMPARE_WITH_TIMEOUT(container->count(), 1, 10000);

    KMessageBox::enableAllMessages();

    delete attach.mw.data();
}

void TmuxIntegrationTest::testFractalSplitDownRight8()
{
    const int depth = 8;
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    // Use a large window so deep splits don't hit tmux minimum pane size
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx, 256, 64);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Show and activate the window so setFocus() works
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    const auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *controller = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(controller);

    // Perform alternating horizontal/vertical splits: )()()...
    const int expectedPanes = depth + 1;

    // Look up the split actions — these are the actual hotkey handlers
    // Ctrl+( = split-view-left-right (horizontal), Ctrl+) = split-view-top-bottom (vertical)
    QAction *splitH = attach.mw->actionCollection()->action(QStringLiteral("split-view-left-right"));
    QAction *splitV = attach.mw->actionCollection()->action(QStringLiteral("split-view-top-bottom"));
    QVERIFY2(splitH, "split-view-left-right action not found");
    QVERIFY2(splitV, "split-view-top-bottom action not found");

    for (int i = 0; i < depth; ++i) {
        // Alternate: ( ) ( ) ...
        QAction *action = (i % 2 == 0) ? splitH : splitV;
        action->trigger();

        // Wait for pane count to increase
        int expectedCount = i + 2;
        QTRY_VERIFY_WITH_TIMEOUT(
            [&]() {
                auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
                if (!container)
                    return false;
                for (int t = 0; t < container->count(); ++t) {
                    auto *splitter = container->viewSplitterAt(t);
                    if (splitter && splitter->findChildren<TerminalDisplay *>().size() == expectedCount) {
                        return true;
                    }
                }
                return false;
            }(),
            10000);
    }

    // Verify tmux has the expected number of panes
    QProcess listPanes;
    listPanes.start(tmuxPath,
                    {QStringLiteral("-S"),
                     ctx.socketPath,
                     QStringLiteral("list-panes"),
                     QStringLiteral("-t"),
                     ctx.sessionName,
                     QStringLiteral("-F"),
                     QStringLiteral("#{pane_id}")});
    QVERIFY(listPanes.waitForFinished(5000));
    QCOMPARE(listPanes.exitCode(), 0);
    QStringList paneLines = QString::fromUtf8(listPanes.readAllStandardOutput()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QCOMPARE(paneLines.size(), expectedPanes);

    // Verify the fractal splitter structure:
    // HSplit[Leaf, VSplit[Leaf, HSplit[Leaf, ...]]]
    // Alternating H/V, nested child always second (right/bottom).
    auto *container = attach.mw->viewManager()->activeContainer();
    QVERIFY(container);
    ViewSplitter *paneSplitter = nullptr;
    for (int i = 0; i < container->count(); ++i) {
        auto *splitter = container->viewSplitterAt(i);
        if (splitter && splitter->findChildren<TerminalDisplay *>().size() == expectedPanes) {
            paneSplitter = splitter;
            break;
        }
    }
    QVERIFY2(paneSplitter, qPrintable(QStringLiteral("Expected a ViewSplitter with %1 TerminalDisplay children").arg(expectedPanes)));

    // Verify the fractal structure: walk the tree always taking the last child.
    // At each level the orientation should alternate H, V, H, V, ...
    if (depth >= 1) {
        ViewSplitter *current = paneSplitter;
        for (int d = 0; d < depth; ++d) {
            Qt::Orientation expectedOrientation = (d % 2 == 0) ? Qt::Horizontal : Qt::Vertical;
            QVERIFY2(current->orientation() == expectedOrientation,
                     qPrintable(QStringLiteral("Depth %1: expected %2 but got %3")
                                    .arg(d)
                                    .arg(expectedOrientation == Qt::Horizontal ? QStringLiteral("Horizontal") : QStringLiteral("Vertical"))
                                    .arg(current->orientation() == Qt::Horizontal ? QStringLiteral("Horizontal") : QStringLiteral("Vertical"))));
            QVERIFY2(current->count() >= 2, qPrintable(QStringLiteral("Depth %1: expected at least 2 children but got %2").arg(d).arg(current->count())));

            // The last child should be a ViewSplitter (except at deepest level)
            auto *lastChild = current->widget(current->count() - 1);
            if (d < depth - 1) {
                auto *nextSplitter = qobject_cast<ViewSplitter *>(lastChild);
                QVERIFY2(nextSplitter, qPrintable(QStringLiteral("Depth %1: last child should be a ViewSplitter").arg(d)));
                current = nextSplitter;
            }
        }
    }

    // Verify the final bottom-right pane has focus.
    // Walk down always taking the last child to find the deepest bottom-right display.
    QWidget *node = paneSplitter;
    while (auto *splitter = qobject_cast<ViewSplitter *>(node)) {
        node = splitter->widget(splitter->count() - 1);
    }
    auto *deepestBottomRight = ViewSplitter::terminalDisplayForWidget(node);
    QVERIFY(deepestBottomRight);
    QTRY_VERIFY_WITH_TIMEOUT(deepestBottomRight->hasFocus(), 5000);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

void TmuxIntegrationTest::testFourEqualPanesTopRightFocused()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // Start with a single pane in a large window so splits don't hit tmux minimum pane size.
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx, 256, 64);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Enlarge the window so tmux panes remain big enough to split multiple
    // times without hitting tmux's minimum pane size; the default offscreen
    // window size (640×480) leaves panes around 30×2 after the first split.
    attach.mw->resize(2048, 1024);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    // "Split horizontally" = draw a horizontal divider = split-view-top-bottom.
    // "Split vertically"   = draw a vertical divider   = split-view-left-right.
    QAction *splitHorizontally = attach.mw->actionCollection()->action(QStringLiteral("split-view-top-bottom"));
    QAction *splitVertically = attach.mw->actionCollection()->action(QStringLiteral("split-view-left-right"));
    QAction *focusAbove = attach.mw->actionCollection()->action(QStringLiteral("focus-view-above"));
    QVERIFY2(splitHorizontally, "split-view-top-bottom action not found");
    QVERIFY2(splitVertically, "split-view-left-right action not found");
    QVERIFY2(focusAbove, "focus-view-above action not found");

    auto findSplitterWithPaneCount = [&](int expected) -> ViewSplitter * {
        auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
        if (!container)
            return nullptr;
        for (int t = 0; t < container->count(); ++t) {
            auto *splitter = container->viewSplitterAt(t);
            if (splitter && splitter->findChildren<TerminalDisplay *>().size() == expected) {
                return splitter;
            }
        }
        return nullptr;
    };

    // 1. Split horizontally: top | bottom (focus bottom).
    splitHorizontally->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(findSplitterWithPaneCount(2) != nullptr, 10000);

    // 2. Split vertically: split the bottom pane into bottom-left | bottom-right (focus bottom-right).
    splitVertically->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(findSplitterWithPaneCount(3) != nullptr, 10000);

    // 3. Focus the topmost pane (the original top pane that still spans full width).
    // Wait for tmux to ack the select-pane (controllerChanged → requestSelectPane)
    // so the next split targets the now-active top pane rather than the previously
    // active bottom-right one. ctrl->activePaneId() is updated synchronously from
    // tmux notifications.
    auto *ctrl = TmuxControllerRegistry::instance()->controllerForSession(attach.mw->viewManager()->sessions().first());
    QVERIFY(ctrl);
    const int topPaneId = 0; // First pane created in this session.
    focusAbove->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(ctrl->activePaneId() == topPaneId, 5000);

    // 4. Split vertically: split the top pane into top-left | top-right (focus top-right).
    splitVertically->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(findSplitterWithPaneCount(4) != nullptr, 10000);
    ViewSplitter *paneSplitter = findSplitterWithPaneCount(4);
    QVERIFY(paneSplitter);

    // Expected structure: outer vertical splitter (top/bottom), each child a horizontal
    // splitter (left/right) with two TerminalDisplays.
    QCOMPARE(paneSplitter->orientation(), Qt::Vertical);
    QCOMPARE(paneSplitter->count(), 2);
    auto *topSplitter = qobject_cast<ViewSplitter *>(paneSplitter->widget(0));
    auto *bottomSplitter = qobject_cast<ViewSplitter *>(paneSplitter->widget(1));
    QVERIFY2(topSplitter, "Expected top child to be a ViewSplitter");
    QVERIFY2(bottomSplitter, "Expected bottom child to be a ViewSplitter");
    QCOMPARE(topSplitter->orientation(), Qt::Horizontal);
    QCOMPARE(bottomSplitter->orientation(), Qt::Horizontal);
    QCOMPARE(topSplitter->count(), 2);
    QCOMPARE(bottomSplitter->count(), 2);

    auto *topLeft = ViewSplitter::terminalDisplayForWidget(topSplitter->widget(0));
    auto *topRight = ViewSplitter::terminalDisplayForWidget(topSplitter->widget(1));
    auto *bottomLeft = ViewSplitter::terminalDisplayForWidget(bottomSplitter->widget(0));
    auto *bottomRight = ViewSplitter::terminalDisplayForWidget(bottomSplitter->widget(1));
    QVERIFY(topLeft);
    QVERIFY(topRight);
    QVERIFY(bottomLeft);
    QVERIFY(bottomRight);

    // Assert all four panes are equally sized. Tmux splits its cell grid, not
    // pixels: an N-cell pane split in two yields (N-1)/2 and (N-1)/2 (or the
    // split is off by one cell when N-1 is odd). Translating back to pixels
    // gives up to one cell's worth of difference, so tolerate that.
    auto approxEqual = [](int a, int b) {
        return std::abs(a - b) <= 20;
    };
    const QList<int> outerSizes = paneSplitter->sizes();
    QCOMPARE(outerSizes.size(), 2);
    QVERIFY2(approxEqual(outerSizes[0], outerSizes[1]),
             qPrintable(QStringLiteral("Outer top/bottom sizes not equal: %1 vs %2").arg(outerSizes[0]).arg(outerSizes[1])));

    const QList<int> topSizes = topSplitter->sizes();
    QCOMPARE(topSizes.size(), 2);
    QVERIFY2(approxEqual(topSizes[0], topSizes[1]), qPrintable(QStringLiteral("Top left/right sizes not equal: %1 vs %2").arg(topSizes[0]).arg(topSizes[1])));

    const QList<int> bottomSizes = bottomSplitter->sizes();
    QCOMPARE(bottomSizes.size(), 2);
    QVERIFY2(approxEqual(bottomSizes[0], bottomSizes[1]),
             qPrintable(QStringLiteral("Bottom left/right sizes not equal: %1 vs %2").arg(bottomSizes[0]).arg(bottomSizes[1])));

    // Top-right pane is the newly-split one and should have focus.
    QTRY_VERIFY_WITH_TIMEOUT(topRight->hasFocus(), 5000);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

// Ctrl+Shift+( (split-view-left-right) then focus-back to the original pane
// and Ctrl+Shift+) (split-view-top-bottom) must yield a nested layout:
// outer Horizontal splitter with children [Vertical(original, newBottom), firstRight].
// This exercises both keyboard shortcuts and the user-initiated focus echo
// that keeps tmux's active pane in sync so the second split targets the
// originally focused pane and not the first-split's right pane.
void TmuxIntegrationTest::testSplitShortcutFocusInitialSplitAgain()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // Start with a single pane in a large window so splits don't hit tmux minimum pane size.
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx, 256, 64);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);

    // Enlarge the window so tmux panes remain big enough to split multiple
    // times without hitting tmux's minimum pane size; the default offscreen
    // window size (640×480) leaves panes around 30×2 after the first split.
    attach.mw->resize(2048, 768);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    auto sessions = attach.mw->viewManager()->sessions();
    QVERIFY(!sessions.isEmpty());
    auto *ctrl = TmuxControllerRegistry::instance()->controllerForSession(sessions.first());
    QVERIFY(ctrl);
    const int originalPaneId = ctrl->paneIdForSession(sessions.first());
    QVERIFY(originalPaneId >= 0);

    auto originalViews = sessions.first()->views();
    QVERIFY(!originalViews.isEmpty());
    auto *originalDisplay = originalViews.first();

    auto findSplitterWithPaneCount = [&](int expected) -> ViewSplitter * {
        auto *container = attach.mw ? attach.mw->viewManager()->activeContainer() : nullptr;
        if (!container)
            return nullptr;
        for (int t = 0; t < container->count(); ++t) {
            auto *splitter = container->viewSplitterAt(t);
            if (splitter && splitter->findChildren<TerminalDisplay *>().size() == expected) {
                return splitter;
            }
        }
        return nullptr;
    };

    // Focus the initial display so the shortcut resolves against its window.
    originalDisplay->setFocus(Qt::OtherFocusReason);
    QTRY_COMPARE_WITH_TIMEOUT(QApplication::focusWidget(), static_cast<QWidget *>(originalDisplay), 5000);

    // 1. Ctrl+Shift+( → split-view-left-right. The shortcut is declared as
    // `Ctrl+(` (Qt::CTRL | Qt::Key_ParenLeft). QTest::keyClick posts that key
    // with only ControlModifier to match the declared sequence; the Shift is
    // implicit in Key_ParenLeft. New pane appears on the right and takes focus.
    QTest::keyClick(originalDisplay, Qt::Key_ParenLeft, Qt::ControlModifier);
    QTRY_VERIFY_WITH_TIMEOUT(findSplitterWithPaneCount(2) != nullptr, 10000);
    ViewSplitter *twoPaneSplitter = findSplitterWithPaneCount(2);
    QVERIFY(twoPaneSplitter);
    QCOMPARE(twoPaneSplitter->orientation(), Qt::Horizontal);

    // Identify the first-split's new display (the one that isn't the original).
    auto twoTerminals = twoPaneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(twoTerminals.size(), 2);
    TerminalDisplay *firstRightDisplay = nullptr;
    for (auto *td : twoTerminals) {
        if (td != originalDisplay) {
            firstRightDisplay = td;
            break;
        }
    }
    QVERIFY2(firstRightDisplay, "Expected a new TerminalDisplay after first split");
    QTRY_VERIFY_WITH_TIMEOUT(firstRightDisplay->hasFocus(), 5000);

    // 2. Focus back to the initial (left) pane via the focus-view-left shortcut action.
    // Using the action path routes through ShortcutFocusReason, which echoes to tmux
    // via requestSelectPane — required so the next split targets the original pane.
    QAction *focusLeft = attach.mw->actionCollection()->action(QStringLiteral("focus-view-left"));
    QVERIFY2(focusLeft, "focus-view-left action not found");
    focusLeft->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(ctrl->activePaneId() == originalPaneId, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(originalDisplay->hasFocus(), 5000);

    // 3. Ctrl+Shift+) → split-view-top-bottom on the now-active original pane.
    // Declared as `Ctrl+)` (Qt::CTRL | Qt::Key_ParenRight); same rationale as above.
    QTest::keyClick(originalDisplay, Qt::Key_ParenRight, Qt::ControlModifier);
    QTRY_VERIFY_WITH_TIMEOUT(findSplitterWithPaneCount(3) != nullptr, 10000);
    ViewSplitter *paneSplitter = findSplitterWithPaneCount(3);
    QVERIFY(paneSplitter);

    // Find the second-split's new display (not original, not firstRight).
    auto allTerminals = paneSplitter->findChildren<TerminalDisplay *>();
    QCOMPARE(allTerminals.size(), 3);
    TerminalDisplay *newBottomDisplay = nullptr;
    for (auto *td : allTerminals) {
        if (td != originalDisplay && td != firstRightDisplay) {
            newBottomDisplay = td;
            break;
        }
    }
    QVERIFY2(newBottomDisplay, "Expected a new TerminalDisplay after second split");
    QTRY_VERIFY_WITH_TIMEOUT(newBottomDisplay->hasFocus(), 5000);

    // 4. Assert final layout:
    //   Horizontal[ Vertical[original, newBottom], firstRight ]
    QCOMPARE(paneSplitter->orientation(), Qt::Horizontal);
    QCOMPARE(paneSplitter->count(), 2);

    auto *leftChild = qobject_cast<ViewSplitter *>(paneSplitter->widget(0));
    auto *rightChild = ViewSplitter::terminalDisplayForWidget(paneSplitter->widget(1));
    QVERIFY2(leftChild, "Expected left child of outer splitter to be a ViewSplitter");
    QVERIFY2(rightChild, "Expected right child of outer splitter to be a TerminalDisplay");
    QCOMPARE(rightChild, firstRightDisplay);

    QCOMPARE(leftChild->orientation(), Qt::Vertical);
    QCOMPARE(leftChild->count(), 2);
    auto *topDisplay = ViewSplitter::terminalDisplayForWidget(leftChild->widget(0));
    auto *bottomDisplay = ViewSplitter::terminalDisplayForWidget(leftChild->widget(1));
    QVERIFY2(topDisplay, "Expected top child of nested splitter to be a TerminalDisplay");
    QVERIFY2(bottomDisplay, "Expected bottom child of nested splitter to be a TerminalDisplay");
    QCOMPARE(topDisplay, originalDisplay);
    QCOMPARE(bottomDisplay, newBottomDisplay);

    // Cleanup
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    QTRY_VERIFY_WITH_TIMEOUT(!attach.mw, 10000);
    delete attach.mw.data();
}

namespace
{
QProcess *bridgeProcess(TmuxProcessBridge *bridge)
{
    return bridge ? bridge->findChild<QProcess *>() : nullptr;
}

bool connectionBannerVisibleTo(TerminalDisplay *view)
{
    if (view == nullptr) {
        return false;
    }
    auto *banner = view->findChild<KMessageWidget *>(QStringLiteral("tmuxUnresponsiveBanner"));
    return banner != nullptr && banner->isVisibleTo(view);
}

QAction *reconnectActionFor(TerminalDisplay *view)
{
    if (view == nullptr) {
        return nullptr;
    }
    auto *banner = view->findChild<KMessageWidget *>(QStringLiteral("tmuxUnresponsiveBanner"));
    if (banner == nullptr) {
        return nullptr;
    }
    const auto actions = banner->actions();
    for (QAction *action : actions) {
        if (action->objectName() == QLatin1String("tmuxReconnectAction")) {
            return action;
        }
    }
    return nullptr;
}

TerminalDisplay *firstViewOf(MainWindow *mw)
{
    if (mw == nullptr || mw->viewManager()->sessions().isEmpty()) {
        return nullptr;
    }
    const auto views = mw->viewManager()->sessions().first()->views();
    return views.isEmpty() ? nullptr : views.first();
}

QString runTmux(const QString &tmuxPath, const TmuxTestFixture::SessionContext &ctx, const QStringList &args)
{
    QProcess p;
    p.start(tmuxPath, QStringList{QStringLiteral("-S"), ctx.socketPath} + args);
    p.waitForFinished(5000);
    return QString::fromUtf8(p.readAllStandardOutput());
}

// Paint the frame a full-screen TUI like Claude Code leaves on the alternate
// screen: the top `blankTopRows` rows empty, ROWnn on every row below down to
// the last, the cursor parked on an input row above the bottom, and no further
// output — so whatever kmux shows afterwards came from recovery alone.
// Returns tmux's own rows.
QStringList paintTuiFrame(const QString &tmuxPath, const TmuxTestFixture::SessionContext &ctx, int lines, int blankTopRows)
{
    // Concatenated: QString::arg would read printf's %02d as a placeholder.
    const QString script = QStringLiteral("printf '\\033[?1049h\\033[2J'; for i in $(seq ") + QString::number(blankTopRows + 1) + QLatin1Char(' ')
        + QString::number(lines) + QStringLiteral("); do printf '\\033[%d;1HROW%02d' $i $i; done; printf '\\033[") + QString::number(lines - 2)
        + QStringLiteral(";3H'; exec sleep 600");
    runTmux(tmuxPath, ctx, {QStringLiteral("send-keys"), QStringLiteral("-t"), ctx.sessionName, script, QStringLiteral("Enter")});
    const QString last = QStringLiteral("ROW%1").arg(lines, 2, 10, QLatin1Char('0'));
    QElapsedTimer timer;
    timer.start();
    QString screen;
    while (timer.elapsed() < 5000) {
        screen = runTmux(tmuxPath, ctx, {QStringLiteral("capture-pane"), QStringLiteral("-p"), QStringLiteral("-t"), ctx.sessionName});
        if (screen.contains(last)) {
            break;
        }
        QTest::qWait(50);
    }
    QStringList rows = screen.split(QLatin1Char('\n')).mid(0, lines);
    for (QString &row : rows) {
        while (!row.isEmpty() && row.back().isSpace()) {
            row.chop(1);
        }
    }
    return rows;
}

QStringList visibleRows(Session *session, int lines)
{
    QStringList rows;
    if (session == nullptr) {
        return rows;
    }
    Screen *screen = session->emulation()->createWindow()->screen();
    const int histLines = screen->getHistLines();
    for (int row = 0; row < qMin(screen->getLines(), lines); ++row) {
        screen->setSelectionStart(0, histLines + row, false);
        screen->setSelectionEnd(screen->getColumns() - 1, histLines + row, false);
        QString text = screen->selectedText(Screen::PlainText);
        while (!text.isEmpty() && text.back().isSpace()) {
            text.chop(1);
        }
        rows.append(text);
    }
    screen->clearSelection();
    return rows;
}

QString describeRows(const QStringList &tmuxRows, const QStringList &kmuxRows)
{
    QStringList out;
    for (int i = 0; i < qMax(tmuxRows.size(), kmuxRows.size()); ++i) {
        out.append(QStringLiteral("%1: tmux=%2 kmux=%3").arg(i).arg(tmuxRows.value(i), kmuxRows.value(i)));
    }
    return out.join(QLatin1Char('\n'));
}

// Wipe kmux's local copy of the pane, so the rows seen after a reconnect can
// only have come from that reconnect's recovery.
void wipeLocalScreen(Session *session)
{
    static const char wipe[] = "\033[2J\033[H";
    session->emulation()->receiveData(wipe, sizeof(wipe) - 1);
}
} // namespace

void TmuxIntegrationTest::testTransportDeathAutoReconnects()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    QPointer<MainWindow> mwGuard(attach.mw);

    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"),
                    ctx.socketPath,
                    QStringLiteral("send-keys"),
                    QStringLiteral("-t"),
                    ctx.sessionName,
                    QStringLiteral("echo RECONNECT_MARKER"),
                    QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));

    Session *paneSession = attach.mw->viewManager()->sessions().first();
    QVERIFY(paneSession);
    Session *const paneSessionBeforeReconnect = paneSession;
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(paneSession).contains(QStringLiteral("RECONNECT_MARKER")), 10000);

    auto *proc = bridgeProcess(attach.bridge);
    QVERIFY(proc);
    const QString sessionName = attach.bridge->controller()->sessionName();
    QVERIFY(!sessionName.isEmpty());
    proc->kill();

    QTRY_VERIFY_WITH_TIMEOUT(mwGuard && attach.mw->viewManager()->sessions().count() >= 1, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!connectionBannerVisibleTo(firstViewOf(attach.mw)), 10000);

    QCOMPARE(attach.bridge->controller()->sessionName(), sessionName);
    paneSession = attach.mw->viewManager()->sessions().first();
    QVERIFY(paneSession);
    QCOMPARE(paneSession, paneSessionBeforeReconnect);
    QTRY_VERIFY_WITH_TIMEOUT(readSessionScreenText(paneSession).contains(QStringLiteral("RECONNECT_MARKER")), 10000);

    QProcess listSessions;
    listSessions.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-sessions")});
    QVERIFY(listSessions.waitForFinished(5000));
    QCOMPARE(listSessions.exitCode(), 0);
    QVERIFY(QString::fromUtf8(listSessions.readAllStandardOutput()).contains(ctx.sessionName));

    delete attach.mw.data();
}

// Claude Code paints its frame on the alternate screen with the top row
// blank. Recovery replays `capture-pane`, whose first line is then empty — and
// the gateway dropped leading blank lines from every command response, so the
// whole frame landed one row too high per blank top row, with as many blank
// rows left at the bottom. Every reconnect recovers the frame again.
void TmuxIntegrationTest::testRecoveredRowsMatchTmuxAcrossReconnect()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    constexpr int lines = 12;
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 40, lines);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    const QStringList tmuxRows = paintTuiFrame(tmuxPath, ctx, lines, 2);
    QCOMPARE(tmuxRows.size(), lines);
    QCOMPARE(runTmux(tmuxPath,
                     ctx,
                     {QStringLiteral("display-message"), QStringLiteral("-p"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("#{alternate_on}")})
                 .trimmed(),
             QStringLiteral("1"));

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    QPointer<MainWindow> mwGuard(attach.mw);
    Session *paneSession = attach.mw->viewManager()->sessions().first();
    QVERIFY(paneSession);

    QTRY_VERIFY_WITH_TIMEOUT(visibleRows(paneSession, lines).join(QLatin1Char('\n')).contains(tmuxRows.last()), 10000);
    QTest::qWait(300);
    QVERIFY2(visibleRows(paneSession, lines) == tmuxRows,
             qPrintable(QStringLiteral("after attach:\n") + describeRows(tmuxRows, visibleRows(paneSession, lines))));

    wipeLocalScreen(paneSession);
    auto *proc = bridgeProcess(attach.bridge);
    QVERIFY(proc);
    proc->kill();
    QTRY_VERIFY_WITH_TIMEOUT(mwGuard && !connectionBannerVisibleTo(firstViewOf(attach.mw))
                                 && visibleRows(paneSession, lines).join(QLatin1Char('\n')).contains(tmuxRows.last()),
                             10000);
    QTest::qWait(300);
    QVERIFY2(visibleRows(paneSession, lines) == tmuxRows,
             qPrintable(QStringLiteral("after reconnect:\n") + describeRows(tmuxRows, visibleRows(paneSession, lines))));

    delete mwGuard.data();
}

// The same frame, one blank top row as Claude Code leaves it, recovered by the
// unresponsive banner's Retry — the path that showed it two rows too high.
void TmuxIntegrationTest::testRecoveredRowsMatchTmuxAfterRetry()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    const QString killPath = QStandardPaths::findExecutable(QStringLiteral("kill"));
    if (killPath.isEmpty()) {
        QSKIP("kill(1) not found.");
    }

    constexpr int lines = 12;
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("bash --norc --noprofile"), tmuxPath, m_tmuxTmpDir.path(), ctx, 40, lines);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    const QStringList tmuxRows = paintTuiFrame(tmuxPath, ctx, lines, 1);
    QCOMPARE(tmuxRows.size(), lines);

    const QString pidFile = m_tmuxTmpDir.path() + QStringLiteral("/rows-relay.pid");
    const QString wrapper = m_tmuxTmpDir.path() + QStringLiteral("/rows-rsh.sh");
    {
        QFile f(wrapper);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("#!/bin/bash\n\"$@\" | { echo $BASHPID > \"");
        f.write(pidFile.toUtf8());
        f.write("\"; exec cat; }\n");
        f.close();
    }
    QVERIFY(QFile::setPermissions(wrapper, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

    auto *mw = new MainWindow();
    QPointer<MainWindow> mwGuard(mw);
    auto *bridge = new TmuxProcessBridge(mw->viewManager(), mw);
    QVERIFY(bridge->start(tmuxPath,
                          {QStringLiteral("-S"), ctx.socketPath},
                          {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), ctx.sessionName},
                          {wrapper}));
    QTRY_VERIFY_WITH_TIMEOUT(!mw->viewManager()->sessions().isEmpty(), 10000);
    Session *paneSession = mw->viewManager()->sessions().first();
    QTRY_VERIFY_WITH_TIMEOUT(visibleRows(paneSession, lines).join(QLatin1Char('\n')).contains(tmuxRows.last()), 10000);
    QTest::qWait(300);
    QVERIFY2(visibleRows(paneSession, lines) == tmuxRows,
             qPrintable(QStringLiteral("after attach:\n") + describeRows(tmuxRows, visibleRows(paneSession, lines))));

    TmuxGateway *gateway = bridge->controller()->gateway();
    gateway->setCommandTimeoutMs(600);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(pidFile), 10000);
    qint64 relayPid = 0;
    {
        QFile f(pidFile);
        QVERIFY(f.open(QIODevice::ReadOnly));
        relayPid = QString::fromUtf8(f.readAll()).trimmed().toLongLong();
    }
    QVERIFY(relayPid > 0);
    QCOMPARE(QProcess::execute(killPath, {QStringLiteral("-STOP"), QString::number(relayPid)}), 0);
    gateway->sendCommand(TmuxCommand(QStringLiteral("display-message")));

    TerminalDisplay *view = firstViewOf(mw);
    QVERIFY(view);
    QTRY_VERIFY_WITH_TIMEOUT(connectionBannerVisibleTo(view), 10000);
    wipeLocalScreen(paneSession);
    QAction *retry = reconnectActionFor(view);
    QVERIFY(retry);
    retry->trigger();

    QTRY_VERIFY_WITH_TIMEOUT(mwGuard && !connectionBannerVisibleTo(firstViewOf(mw))
                                 && visibleRows(paneSession, lines).join(QLatin1Char('\n')).contains(tmuxRows.last()),
                             10000);
    QTest::qWait(500);
    QVERIFY2(visibleRows(paneSession, lines) == tmuxRows,
             qPrintable(QStringLiteral("after retry:\n") + describeRows(tmuxRows, visibleRows(paneSession, lines))));

    QProcess::execute(killPath, {QStringLiteral("-CONT"), QString::number(relayPid)});
    delete mwGuard.data();
}

void TmuxIntegrationTest::testUnresponsiveBannerRetryReconnects()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    const QString killPath = QStandardPaths::findExecutable(QStringLiteral("kill"));
    if (killPath.isEmpty()) {
        QSKIP("kill(1) not found.");
    }

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    const QString pidFile = m_tmuxTmpDir.path() + QStringLiteral("/retry-relay.pid");
    const QString wrapper = m_tmuxTmpDir.path() + QStringLiteral("/retry-rsh.sh");
    {
        QFile f(wrapper);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("#!/bin/bash\n\"$@\" | { echo $BASHPID > \"");
        f.write(pidFile.toUtf8());
        f.write("\"; exec cat; }\n");
        f.close();
    }
    QVERIFY(QFile::setPermissions(wrapper, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

    auto *mw = new MainWindow();
    QPointer<MainWindow> mwGuard(mw);
    auto *bridge = new TmuxProcessBridge(mw->viewManager(), mw);
    QVERIFY(bridge->start(tmuxPath,
                          {QStringLiteral("-S"), ctx.socketPath},
                          {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), ctx.sessionName},
                          {wrapper}));

    auto *container = mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_VERIFY_WITH_TIMEOUT(container->count() >= 1, 10000);

    auto *controller = bridge->controller();
    QVERIFY(controller);
    TmuxGateway *gateway = controller->gateway();
    QVERIFY(gateway);
    gateway->setCommandTimeoutMs(600);

    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(pidFile), 10000);
    qint64 relayPid = 0;
    {
        QFile f(pidFile);
        QVERIFY(f.open(QIODevice::ReadOnly));
        relayPid = QString::fromUtf8(f.readAll()).trimmed().toLongLong();
    }
    QVERIFY(relayPid > 0);

    QCOMPARE(QProcess::execute(killPath, {QStringLiteral("-STOP"), QString::number(relayPid)}), 0);
    gateway->sendCommand(TmuxCommand(QStringLiteral("display-message")));

    TerminalDisplay *view = firstViewOf(mw);
    QVERIFY(view);
    QTRY_VERIFY_WITH_TIMEOUT(connectionBannerVisibleTo(view), 10000);

    QAction *retry = reconnectActionFor(view);
    QVERIFY2(retry, "Retry action missing on unresponsive banner");
    QVERIFY(retry->isEnabled());
    retry->trigger();

    QTRY_VERIFY_WITH_TIMEOUT(mwGuard && mw->viewManager()->sessions().count() >= 1, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!connectionBannerVisibleTo(firstViewOf(mw)), 10000);
    QCOMPARE(bridge->controller()->sessionName(), ctx.sessionName);

    delete mwGuard.data();
}

void TmuxIntegrationTest::testKillSessionDoesNotInventNewSession()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    QPointer<MainWindow> mwGuard(attach.mw);

    QProcess killSession;
    killSession.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("kill-session"), QStringLiteral("-t"), ctx.sessionName});
    QVERIFY(killSession.waitForFinished(5000));
    QCOMPARE(killSession.exitCode(), 0);

    QTRY_VERIFY_WITH_TIMEOUT(!mwGuard, 10000);

    QProcess listSessions;
    listSessions.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-sessions")});
    QVERIFY(listSessions.waitForFinished(5000));
    const QString listed = QString::fromUtf8(listSessions.readAllStandardOutput());
    QVERIFY2(!listed.contains(ctx.sessionName), qPrintable(QStringLiteral("kill-session invented a replacement session: %1").arg(listed)));

    delete mwGuard.data();
}

void TmuxIntegrationTest::testDetachedWindowReconnectKeepsShowOnlyWindow()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto *app = new Application(makeTestAppParser(), {});
    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    QProcess newWindow;
    newWindow.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("new-window"), QStringLiteral("-t"), ctx.sessionName});
    QVERIFY(newWindow.waitForFinished(5000));
    QTRY_COMPARE_WITH_TIMEOUT(attach.mw->viewManager()->activeContainer()->count(), 2, 10000);

    QAction *detachTab = attach.mw->actionCollection()->action(QStringLiteral("detach-tab"));
    QVERIFY(detachTab);
    attach.mw->viewManager()->activeContainer()->setCurrentIndex(1, Qt::OtherFocusReason);
    detachTab->trigger();

    QPointer<MainWindow> detachedMw;
    QTRY_VERIFY_WITH_TIMEOUT((detachedMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!detachedMw->viewManager()->sessions().isEmpty(), 10000);
    QCOMPARE(detachedMw->viewManager()->activeContainer()->count(), 1);

    auto *detachedBridge = detachedMw->findChild<TmuxProcessBridge *>();
    QVERIFY(detachedBridge);
    QVERIFY(detachedBridge->controller());
    QVERIFY(detachedBridge->controller()->restrictedWindowId() >= 0);

    auto *proc = bridgeProcess(detachedBridge);
    QVERIFY(proc);
    proc->kill();

    QTRY_VERIFY_WITH_TIMEOUT(detachedMw && detachedMw->viewManager()->activeContainer()->count() == 1, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!connectionBannerVisibleTo(firstViewOf(detachedMw)), 10000);
    QCOMPARE(detachedMw->viewManager()->activeContainer()->count(), 1);
    QVERIFY(detachedBridge->controller()->restrictedWindowId() >= 0);
    QCOMPARE(attach.mw->viewManager()->activeContainer()->count(), 1);

    delete detachedMw.data();
    delete attach.mw.data();
}

void TmuxIntegrationTest::testSiblingWindowUnaffectedByReconnect()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto *app = new Application(makeTestAppParser(), {});
    TmuxTestFixture::AttachResult attach;
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));

    QAction *newWindowAction = attach.mw->actionCollection()->action(QStringLiteral("new-window"));
    QVERIFY(newWindowAction);
    newWindowAction->trigger();

    QPointer<MainWindow> newMw;
    QTRY_VERIFY_WITH_TIMEOUT((newMw = findOtherMainWindow(attach.mw)) != nullptr, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!newMw->viewManager()->sessions().isEmpty(), 10000);

    Session *sourceSession = attach.mw->viewManager()->sessions().first();
    QVERIFY(sourceSession);
    const QString sourceName = attach.bridge->controller()->sessionName();

    auto *newBridge = newMw->findChild<TmuxProcessBridge *>();
    QVERIFY(newBridge);
    auto *proc = bridgeProcess(newBridge);
    QVERIFY(proc);
    proc->kill();

    QTRY_VERIFY_WITH_TIMEOUT(newMw && newMw->viewManager()->sessions().count() >= 1, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!connectionBannerVisibleTo(firstViewOf(newMw)), 10000);

    QVERIFY(attach.mw);
    QVERIFY(!attach.mw->viewManager()->sessions().isEmpty());
    QCOMPARE(attach.bridge->controller()->sessionName(), sourceName);
    QVERIFY(bridgeProcess(attach.bridge));
    QCOMPARE(bridgeProcess(attach.bridge)->state(), QProcess::Running);

    delete newMw.data();
    delete attach.mw.data();
}

void TmuxIntegrationTest::testNamelessLaunchReconnectsViaLearnedSessionName()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto *mw = new MainWindow();
    QPointer<MainWindow> mwGuard(mw);
    auto *bridge = new TmuxProcessBridge(mw->viewManager(), mw);
    // No -s / -t in the launch command: attach to the only session and learn its name.
    QVERIFY(bridge->start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath}, {QStringLiteral("attach-session")}));

    auto *container = mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_VERIFY_WITH_TIMEOUT(container->count() >= 1, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!bridge->controller()->sessionName().isEmpty(), 10000);
    QCOMPARE(bridge->controller()->sessionName(), ctx.sessionName);

    const QString sessionB = ctx.sessionName + QStringLiteral("-b");
    QProcess newSession;
    newSession.start(tmuxPath,
                     {QStringLiteral("-S"),
                      ctx.socketPath,
                      QStringLiteral("new-session"),
                      QStringLiteral("-d"),
                      QStringLiteral("-s"),
                      sessionB,
                      QStringLiteral("sleep 60")});
    QVERIFY(newSession.waitForFinished(5000));
    QCOMPARE(newSession.exitCode(), 0);

    auto *proc = bridgeProcess(bridge);
    QVERIFY(proc);
    proc->kill();

    QTRY_VERIFY_WITH_TIMEOUT(mwGuard && mw->viewManager()->sessions().count() >= 1, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!connectionBannerVisibleTo(firstViewOf(mw)), 10000);
    QCOMPARE(bridge->controller()->sessionName(), ctx.sessionName);

    QProcess listSessions;
    listSessions.start(tmuxPath, {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("list-sessions")});
    QVERIFY(listSessions.waitForFinished(5000));
    const QString listed = QString::fromUtf8(listSessions.readAllStandardOutput());
    QVERIFY(listed.contains(ctx.sessionName));
    QVERIFY(listed.contains(sessionB));

    delete mwGuard.data();
}

void TmuxIntegrationTest::testReconnectBannerHintsTtyPassword()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    qputenv("KMUX_ASSUME_CONTROLLING_TTY", "1");
    auto restoreTty = qScopeGuard([] {
        qunsetenv("KMUX_ASSUME_CONTROLLING_TTY");
    });

    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 60"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    const QString stamp = m_tmuxTmpDir.path() + QStringLiteral("/rsh-second-call");
    const QString wrapper = m_tmuxTmpDir.path() + QStringLiteral("/rsh-password.sh");
    {
        QFile f(wrapper);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("#!/bin/bash\n");
        f.write("if [[ -f \"");
        f.write(stamp.toUtf8());
        f.write("\" ]]; then exec sleep infinity; fi\n");
        f.write("touch \"");
        f.write(stamp.toUtf8());
        f.write("\"\nexec \"$@\"\n");
        f.close();
    }
    QVERIFY(QFile::setPermissions(wrapper, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

    auto *mw = new MainWindow();
    QPointer<MainWindow> mwGuard(mw);
    auto *bridge = new TmuxProcessBridge(mw->viewManager(), mw);
    QVERIFY(bridge->start(tmuxPath,
                          {QStringLiteral("-S"), ctx.socketPath},
                          {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), ctx.sessionName},
                          {wrapper}));

    auto *container = mw->viewManager()->activeContainer();
    QVERIFY(container);
    QTRY_VERIFY_WITH_TIMEOUT(container->count() >= 1, 10000);

    auto *proc = bridgeProcess(bridge);
    QVERIFY(proc);
    proc->kill();

    // Second rsh invocation sleeps; after 2s the banner should point at the TTY.
    QTRY_VERIFY_WITH_TIMEOUT(connectionBannerVisibleTo(firstViewOf(mw)), 5000);
    auto waitForPasswordHint = [&]() {
        TerminalDisplay *view = firstViewOf(mw);
        if (view == nullptr) {
            return false;
        }
        auto *banner = view->findChild<KMessageWidget *>(QStringLiteral("tmuxUnresponsiveBanner"));
        return banner != nullptr && banner->isVisibleTo(view) && banner->text().contains(QLatin1String("password"), Qt::CaseInsensitive);
    };
    QTRY_VERIFY_WITH_TIMEOUT(waitForPasswordHint(), 5000);

    delete mwGuard.data();
}

namespace
{
bool runOutputProbeTmux(const QString &tmuxPath, const TmuxTestFixture::SessionContext &ctx, const QStringList &arguments, QString *output = nullptr)
{
    QProcess process;
    process.start(tmuxPath, QStringList{QStringLiteral("-S"), ctx.socketPath} + arguments);
    if (!process.waitForFinished(5000) || process.exitCode() != 0) {
        qWarning() << arguments << process.readAllStandardError();
        return false;
    }
    if (output) {
        *output = QString::fromUtf8(process.readAllStandardOutput());
    }
    return true;
}

QString outputProbeCommand()
{
    return QStringLiteral("stty -echo; printf 'PROBE_READY\\n'; cat");
}

bool flushOutputProbe(TmuxGateway *gateway)
{
    auto result = std::make_shared<QPair<bool, bool>>(false, false);
    gateway->sendCommand(TmuxCommand(QStringLiteral("display-message")).flag(QStringLiteral("-p")).arg(QStringLiteral("ready")),
                         [result](bool success, const QString &) {
                             *result = {true, success};
                         });
    return QTest::qWaitFor(
               [&] {
                   return result->first;
               },
               10000)
        && result->second;
}
}

void TmuxIntegrationTest::testHiddenPaneRendering_data()
{
    QTest::addColumn<QString>("hideMode");
    QTest::addColumn<bool>("alternateScreen");
    QTest::addColumn<bool>("resizeWhileHidden");
    for (const QString &mode : {QStringLiteral("tab"), QStringLiteral("window"), QStringLiteral("zoom")}) {
        QTest::newRow(qPrintable(mode + QStringLiteral("-primary"))) << mode << false << false;
        QTest::newRow(qPrintable(mode + QStringLiteral("-alternate"))) << mode << true << false;
        QTest::newRow(qPrintable(mode + QStringLiteral("-primary-resized"))) << mode << false << true;
        QTest::newRow(qPrintable(mode + QStringLiteral("-alternate-resized"))) << mode << true << true;
    }
}

void TmuxIntegrationTest::testHiddenPaneRendering()
{
    QFETCH(QString, hideMode);
    QFETCH(bool, alternateScreen);
    QFETCH(bool, resizeWhileHidden);
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(outputProbeCommand(), tmuxPath, m_tmuxTmpDir.path(), ctx, 120, 40);
    TmuxTestFixture::AttachResult attach;
    auto cleanup = qScopeGuard([&] {
        delete attach.mw.data();
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    auto tmux = [&](const QStringList &args, QString *out = nullptr) {
        return runOutputProbeTmux(tmuxPath, ctx, args, out);
    };
    QString firstPane;
    QVERIFY(tmux({QStringLiteral("display-message"), QStringLiteral("-p"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("#{pane_id}")}, &firstPane));
    firstPane = firstPane.trimmed();
    QString sibling;
    if (hideMode == QLatin1String("zoom")) {
        QVERIFY(tmux({QStringLiteral("split-window"),
                      QStringLiteral("-h"),
                      QStringLiteral("-t"),
                      firstPane,
                      QStringLiteral("-P"),
                      QStringLiteral("-F"),
                      QStringLiteral("#{pane_id}"),
                      outputProbeCommand()},
                     &sibling));
    } else {
        QVERIFY(tmux({QStringLiteral("new-window"),
                      QStringLiteral("-t"),
                      ctx.sessionName,
                      QStringLiteral("-P"),
                      QStringLiteral("-F"),
                      QStringLiteral("#{pane_id}"),
                      outputProbeCommand()},
                     &sibling));
    }
    sibling = sibling.trimmed();
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->resize(1000, 700);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowExposed(attach.mw));
    auto *controller = attach.bridge->controller();
    QTRY_VERIFY_WITH_TIMEOUT(controller->workspaceSnapshot().isValid(), 10000);
    const int paneId = firstPane.mid(1).toInt();
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(paneId), 10000);
    auto *session = controller->sessionForPane(paneId);
    auto *display = session->views().first();
    attach.container->setCurrentIndex(controller->windowToTabIndex().value(controller->windowIdForPane(paneId)), Qt::OtherFocusReason);
    QTRY_VERIFY(display->isVisible());
    auto send = [&](const QString &text) {
        return tmux({QStringLiteral("send-keys"), QStringLiteral("-t"), firstPane, QStringLiteral("-l"), text});
    };
    QString probeHistory;
    QTRY_VERIFY_WITH_TIMEOUT(
        tmux({QStringLiteral("capture-pane"), QStringLiteral("-p"), QStringLiteral("-S"), QStringLiteral("-"), QStringLiteral("-t"), firstPane}, &probeHistory)
            && probeHistory.contains(QLatin1String("PROBE_READY")),
        10000);
    QString initialGrid;
    QTRY_VERIFY_WITH_TIMEOUT(
        tmux({QStringLiteral("display-message"), QStringLiteral("-p"), QStringLiteral("-t"), firstPane, QStringLiteral("#{pane_width}x#{pane_height}")},
             &initialGrid)
            && initialGrid.trimmed() == QStringLiteral("%1x%2").arg(display->columns()).arg(display->lines())
            && session->emulation()->imageSize() == QSize(display->columns(), display->lines()),
        10000);
    // Both initialization replies can enqueue captures. Wait for the gateway
    // to finish those before feeding the live-output part of this test.
    QVERIFY(flushOutputProbe(controller->gateway()));
    QVERIFY(send(QStringLiteral("\033[?25l\033[48;2;180;20;30m\033[2J\033[HBEFORE_HIDDEN\n")));
    auto diagnoseFrame = [&] {
        QString capture;
        tmux({QStringLiteral("capture-pane"), QStringLiteral("-p"), QStringLiteral("-t"), firstPane}, &capture);
        auto *screenWindow = display->screenWindow().data();
        return QStringLiteral("tmux: %1\nkmux: %2\ntrack=%3 current=%4 history=%5 screen=%6x%7 view=%8x%9")
            .arg(capture, session->getAllDisplayedText(false))
            .arg(screenWindow->trackOutput())
            .arg(screenWindow->currentLine())
            .arg(screenWindow->screen()->getHistLines())
            .arg(screenWindow->screen()->getColumns())
            .arg(screenWindow->screen()->getLines())
            .arg(display->columns())
            .arg(display->lines());
    };
    QTRY_VERIFY2_WITH_TIMEOUT(session->getAllDisplayedText(false).contains(QLatin1String("BEFORE_HIDDEN")), qPrintable(diagnoseFrame()), 10000);
    auto background = [&] {
        const QImage image = display->grab().toImage();
        return image.pixelColor(image.width() / 3, image.height() / 3);
    };
    QTRY_VERIFY(background().red() > background().green() + 50);

    if (hideMode == QLatin1String("tab")) {
        attach.container->setCurrentIndex(1, Qt::OtherFocusReason);
    } else if (hideMode == QLatin1String("zoom")) {
        QVERIFY(tmux({QStringLiteral("resize-pane"), QStringLiteral("-Z"), QStringLiteral("-t"), sibling}));
    } else {
        attach.mw->hide();
    }
    QTRY_VERIFY(!display->isVisible());
    // Output and terminal modes must keep advancing while screen-image work is deferred.
    QString text;
    for (int i = 0; i < 100; ++i) {
        text += QStringLiteral("hidden history %1 ★\n").arg(i);
    }
    if (alternateScreen) {
        text += QStringLiteral("\033[?1049h");
    }
    text += QStringLiteral("\033[48;2;20;180;30m\033[2J\033[HAFTER_HIDDEN_★\n");
    QVERIFY(send(text));
    QTRY_VERIFY_WITH_TIMEOUT(session->getAllDisplayedText(false).contains(QLatin1String("AFTER_HIDDEN_")), 10000);
    QCOMPARE(session->isPrimaryScreen(), !alternateScreen);

    QElapsedTimer timer;
    timer.start();
    for (int i = 0; i < 1000; ++i) {
        display->updateImage();
    }
    qInfo() << "Hidden display update ns per call:" << timer.nsecsElapsed() / 1000;
    if (resizeWhileHidden) {
        attach.mw->resize(1080, 740);
    }
    if (hideMode == QLatin1String("tab")) {
        attach.container->setCurrentIndex(0, Qt::OtherFocusReason);
    } else if (hideMode == QLatin1String("zoom")) {
        QVERIFY(tmux({QStringLiteral("resize-pane"), QStringLiteral("-Z"), QStringLiteral("-t"), sibling}));
    } else {
        attach.mw->show();
    }
    QTRY_VERIFY(display->isVisible());
    // Inspect rendered pixels, not just the emulator's backing screen.
    QTRY_VERIFY(background().green() > background().red() + 50);
    display->setFocus(Qt::OtherFocusReason);
    QTest::keyClicks(display, QStringLiteral("INPUT_AFTER_REVEAL"));
    QTest::keyClick(display, Qt::Key_Return);
    QTRY_VERIFY_WITH_TIMEOUT(session->getAllDisplayedText(false).contains(QLatin1String("INPUT_AFTER_REVEAL")), 10000);
    QString grid;
    QTRY_VERIFY(
        tmux({QStringLiteral("display-message"), QStringLiteral("-p"), QStringLiteral("-t"), firstPane, QStringLiteral("#{pane_width}x#{pane_height}")}, &grid)
        && grid.trimmed() == QStringLiteral("%1x%2").arg(display->columns()).arg(display->lines()));
}

void TmuxIntegrationTest::testHistoryRecoveryLimits_data()
{
    QTest::addColumn<int>("historyLimit");
    QTest::addColumn<bool>("wrapped");
    for (const int limit : {0, 64, -1}) {
        QTest::newRow(qPrintable(QStringLiteral("history-%1").arg(limit))) << limit << false;
        QTest::newRow(qPrintable(QStringLiteral("wrapped-history-%1").arg(limit))) << limit << true;
    }
}

void TmuxIntegrationTest::testHistoryRecoveryLimits()
{
    QFETCH(int, historyLimit);
    QFETCH(bool, wrapped);
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    const auto profile = ProfileManager::instance()->defaultProfile();
    const QVariant oldMode = profile->property<QVariant>(Profile::HistoryMode);
    const QVariant oldSize = profile->property<QVariant>(Profile::HistorySize);
    profile->setProperty(Profile::HistoryMode, historyLimit < 0 ? Enum::UnlimitedHistory : historyLimit == 0 ? Enum::NoHistory : Enum::FixedSizeHistory);
    profile->setProperty(Profile::HistorySize, qMax(0, historyLimit));
    auto restoreProfile = qScopeGuard([&] {
        profile->setProperty(Profile::HistoryMode, oldMode);
        profile->setProperty(Profile::HistorySize, oldSize);
    });
    QFile payload(m_tmuxTmpDir.path() + QStringLiteral("/history-payload"));
    QVERIFY(payload.open(QIODevice::WriteOnly | QIODevice::Truncate));
    for (int i = 0; i < 600; ++i) {
        payload.write(QStringLiteral("\033[32mHISTORY_%1_★%2\033[0m\n")
                          .arg(i, 4, 10, QLatin1Char('0'))
                          .arg(wrapped ? QString(150, QLatin1Char('x')) : QString())
                          .toUtf8());
    }
    payload.write("\033[2J\033[H\033[5;7HRECOVERED_CURSOR>\033[?25l");
    payload.close();
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("cat '%1'; stty -echo; cat").arg(payload.fileName()), tmuxPath, m_tmuxTmpDir.path(), ctx, 100, 30);
    TmuxTestFixture::AttachResult attach;
    auto cleanup = qScopeGuard([&] {
        delete attach.mw.data();
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    QString capture;
    QTRY_VERIFY(runOutputProbeTmux(tmuxPath, ctx, {QStringLiteral("capture-pane"), QStringLiteral("-p"), QStringLiteral("-t"), ctx.sessionName}, &capture)
                && capture.contains(QLatin1String("RECOVERED_CURSOR>")));
    // A fresh attach and reopen must retain the configured history and cursor alignment.
    for (int pass = 0; pass < 2; ++pass) {
        TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
        auto *session = attach.mw->viewManager()->sessions().first();
        QCOMPARE(session->historySize(), historyLimit);
        QTRY_VERIFY_WITH_TIMEOUT(session->getAllDisplayedText(false).contains(QLatin1String("RECOVERED_CURSOR>")), 10000);
        auto *screen = session->views().first()->screenWindow()->screen();
        QTRY_COMPARE(screen->getCursorY(), 4);
        QCOMPARE(screen->getCursorX(), 23);
        if (historyLimit == 0) {
            QCOMPARE(screen->getHistLines(), 0);
        } else {
            QVERIFY(screen->getHistLines() >= (historyLimit < 0 ? 500 : historyLimit));
            screen->setSelectionStart(0, 0, false);
            screen->setSelectionEnd(screen->getColumns() - 1, screen->getHistLines() - 1, false);
            const QString history = screen->selectedText(Screen::PlainText);
            QVERIFY(history.contains(wrapped ? QLatin1String("HISTORY_0580_") : QLatin1String("HISTORY_0560_")));
            QCOMPARE(history.contains(QLatin1String("HISTORY_0000_")), historyLimit < 0);
            screen->clearSelection();
        }
        attach.mw->resize(1000, 700);
        attach.mw->show();
        QVERIFY(QTest::qWaitForWindowExposed(attach.mw));
        auto *view = session->views().first();
        view->setFocus(Qt::OtherFocusReason);
        QTest::keyClicks(view, QStringLiteral("RECOVERY_INPUT"));
        QTest::keyClick(view, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(session->getAllDisplayedText(false).contains(QLatin1String("RECOVERY_INPUT")), 10000);
        delete attach.mw.data();
        // Recreate the same authoritative frame before the next attach.
        QVERIFY(runOutputProbeTmux(tmuxPath,
                                   ctx,
                                   {QStringLiteral("respawn-pane"),
                                    QStringLiteral("-k"),
                                    QStringLiteral("-t"),
                                    ctx.sessionName,
                                    QStringLiteral("cat '%1'; stty -echo; cat").arg(payload.fileName())}));
        QTRY_VERIFY(runOutputProbeTmux(tmuxPath, ctx, {QStringLiteral("capture-pane"), QStringLiteral("-p"), QStringLiteral("-t"), ctx.sessionName}, &capture)
                    && capture.contains(QLatin1String("RECOVERED_CURSOR>")));
    }
}

void TmuxIntegrationTest::testDetachedPaneOutputLifecycle()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(outputProbeCommand(), tmuxPath, m_tmuxTmpDir.path(), ctx, 100, 30);
    auto tmux = [&](const QStringList &args, QString *out = nullptr) {
        return runOutputProbeTmux(tmuxPath, ctx, args, out);
    };
    QString pane;
    QVERIFY(tmux({QStringLiteral("new-window"),
                  QStringLiteral("-t"),
                  ctx.sessionName,
                  QStringLiteral("-P"),
                  QStringLiteral("-F"),
                  QStringLiteral("#{pane_id}"),
                  outputProbeCommand()},
                 &pane));
    pane = pane.trimmed();
    const int paneId = pane.mid(1).toInt();
    auto *app = new Application(makeTestAppParser(), {});
    TmuxTestFixture::AttachResult attach;
    QPointer<MainWindow> detached;
    auto cleanup = qScopeGuard([&] {
        delete detached.data();
        delete attach.mw.data();
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    attachKonsoleViaApp(*app, tmuxPath, ctx, attach);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowExposed(attach.mw));
    auto *controller = attach.bridge->controller();
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(paneId), 10000);
    const int windowId = controller->windowIdForPane(paneId);
    attach.container->setCurrentIndex(controller->windowToTabIndex().value(windowId), Qt::OtherFocusReason);
    auto *detachAction = attach.mw->actionCollection()->action(QStringLiteral("detach-tab"));
    QVERIFY(detachAction);
    detachAction->trigger();
    QTRY_VERIFY_WITH_TIMEOUT((detached = findOtherMainWindow(attach.mw)), 10000);
    auto *bridge = detached->findChild<TmuxProcessBridge *>();
    QVERIFY(bridge);
    auto *detachedController = bridge->controller();
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(paneId), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(paneId)->getAllDisplayedText(false).contains(QLatin1String("PROBE_READY")), 10000);
    QSignalSpy sourceOutput(controller->gateway(), &TmuxGateway::outputReceived);
    QVERIFY(tmux({QStringLiteral("send-keys"), QStringLiteral("-t"), pane, QStringLiteral("-l"), QStringLiteral("DETACHED_OUTPUT\n")}));
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(paneId)->getAllDisplayedText(false).contains(QLatin1String("DETACHED_OUTPUT")), 10000);
    QVERIFY(flushOutputProbe(controller->gateway()));
    const auto untrackedOutput = [&](int id) {
        return std::count_if(sourceOutput.cbegin(), sourceOutput.cend(), [id](const auto &notification) {
            return notification.first().toInt() == id;
        });
    };
    QCOMPARE(untrackedOutput(paneId), 0);

    // Splits created while detached must also stream to their owning window.
    QString splitPane;
    QVERIFY(tmux({QStringLiteral("split-window"),
                  QStringLiteral("-h"),
                  QStringLiteral("-t"),
                  pane,
                  QStringLiteral("-P"),
                  QStringLiteral("-F"),
                  QStringLiteral("#{pane_id}"),
                  outputProbeCommand()},
                 &splitPane));
    splitPane = splitPane.trimmed();
    const int splitId = splitPane.mid(1).toInt();
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(splitId), 10000);
    QVERIFY(flushOutputProbe(controller->gateway()));
    sourceOutput.clear();
    QVERIFY(tmux({QStringLiteral("send-keys"), QStringLiteral("-t"), splitPane, QStringLiteral("-l"), QStringLiteral("SPLIT_OUTPUT\n")}));
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(splitId)->getAllDisplayedText(false).contains(QLatin1String("SPLIT_OUTPUT")), 10000);
    QVERIFY(flushOutputProbe(controller->gateway()));
    QCOMPARE(untrackedOutput(splitId), 0);

    // Pane ownership can move between windows without a detach/merge action.
    const int sourcePaneId = controller->activePaneId();
    QVERIFY(sourcePaneId >= 0);
    QVERIFY(tmux({QStringLiteral("move-pane"),
                  QStringLiteral("-h"),
                  QStringLiteral("-s"),
                  splitPane,
                  QStringLiteral("-t"),
                  QLatin1Char('%') + QString::number(sourcePaneId)}));
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(splitId), 10000);
    QVERIFY(flushOutputProbe(controller->gateway()));
    QVERIFY(tmux({QStringLiteral("send-keys"), QStringLiteral("-t"), splitPane, QStringLiteral("-l"), QStringLiteral("MOVED_TO_SOURCE\n")}));
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(splitId)->getAllDisplayedText(false).contains(QLatin1String("MOVED_TO_SOURCE")), 10000);
    QVERIFY(tmux({QStringLiteral("move-pane"), QStringLiteral("-h"), QStringLiteral("-s"), splitPane, QStringLiteral("-t"), pane}));
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(splitId), 10000);
    QVERIFY(flushOutputProbe(detachedController->gateway()));
    QVERIFY(tmux({QStringLiteral("send-keys"), QStringLiteral("-t"), splitPane, QStringLiteral("-l"), QStringLiteral("MOVED_TO_DETACHED\n")}));
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(splitId)->getAllDisplayedText(false).contains(QLatin1String("MOVED_TO_DETACHED")), 10000);

    // Reconnect creates a new control client whose output subscriptions must be restored.
    auto *process = bridgeProcess(bridge);
    QVERIFY(process);
    auto *oldGateway = detachedController->gateway();
    process->kill();
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->gateway() != oldGateway, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(paneId)->getAllDisplayedText(false).contains(QLatin1String("DETACHED_OUTPUT")), 15000);
    QVERIFY(tmux({QStringLiteral("send-keys"), QStringLiteral("-t"), splitPane, QStringLiteral("-l"), QStringLiteral("RECONNECTED_OUTPUT\n")}));
    QTRY_VERIFY_WITH_TIMEOUT(detachedController->sessionForPane(splitId)->getAllDisplayedText(false).contains(QLatin1String("RECONNECTED_OUTPUT")), 10000);

    auto *mergeAction = detached->actionCollection()->action(QStringLiteral("merge-tab"));
    QVERIFY(mergeAction);
    mergeAction->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(!detached, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(splitId), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(splitId)->getAllDisplayedText(false).contains(QLatin1String("RECONNECTED_OUTPUT")), 10000);
    QVERIFY(tmux({QStringLiteral("send-keys"), QStringLiteral("-t"), splitPane, QStringLiteral("-l"), QStringLiteral("MERGED_OUTPUT\n")}));
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(splitId)->getAllDisplayedText(false).contains(QLatin1String("MERGED_OUTPUT")), 10000);

    // Closing the last window displaying a pane must not stall its program.
    attach.container->setCurrentIndex(controller->windowToTabIndex().value(windowId), Qt::OtherFocusReason);
    detachAction->trigger();
    QTRY_VERIFY_WITH_TIMEOUT((detached = findOtherMainWindow(attach.mw)), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(detached->viewManager()->sessions().size() == 2, 10000);
    delete detached.data();
    const QString finishedPath = m_tmuxTmpDir.path() + QStringLiteral("/background-finished");
    QFile writer(m_tmuxTmpDir.path() + QStringLiteral("/background-writer.py"));
    QVERIFY(writer.open(QIODevice::WriteOnly | QIODevice::Truncate));
    writer.write("import pathlib, sys, time\nfor i in range(30000):\n    print('BACKGROUND_LINE_' + str(i))\nprint('BACKGROUND_COMPLETE', flush=True)\n");
    writer.write(QStringLiteral("pathlib.Path('%1').touch()\ntime.sleep(300)\n").arg(finishedPath).toUtf8());
    writer.close();
    QVERIFY(
        tmux({QStringLiteral("respawn-pane"), QStringLiteral("-k"), QStringLiteral("-t"), splitPane, QStringLiteral("python3 '%1'").arg(writer.fileName())}));
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(finishedPath), 15000);
    controller->unhideWindow(windowId);
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(splitId), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(splitId)->getAllDisplayedText(false).contains(QLatin1String("BACKGROUND_COMPLETE")), 10000);
}

void TmuxIntegrationTest::testMetadataChangesAfterIdle()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 300"), tmuxPath, m_tmuxTmpDir.path(), ctx, 120, 40);
    TmuxTestFixture::AttachResult attach;
    auto cleanup = qScopeGuard([&] {
        delete attach.mw.data();
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    auto tmux = [&](const QStringList &args, QString *out = nullptr) {
        return runOutputProbeTmux(tmuxPath, ctx, args, out);
    };
    QString pane;
    QVERIFY(tmux({QStringLiteral("new-window"),
                  QStringLiteral("-d"),
                  QStringLiteral("-t"),
                  ctx.sessionName,
                  QStringLiteral("-P"),
                  QStringLiteral("-F"),
                  QStringLiteral("#{pane_id}"),
                  QStringLiteral("sleep 300")},
                 &pane));
    pane = pane.trimmed();
    const int paneId = pane.mid(1).toInt();
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->resize(1200, 800);
    attach.mw->show();
    QVERIFY(QTest::qWaitForWindowExposed(attach.mw));
    auto *controller = attach.bridge->controller();
    QTRY_VERIFY_WITH_TIMEOUT(controller->sessionForPane(paneId), 10000);
    Session *session = controller->sessionForPane(paneId);
    session->setTabTitleFormat(Session::LocalTabTitle, QStringLiteral("%n | %d | %w"));
    QTRY_VERIFY_WITH_TIMEOUT(session->getDynamicTitle().contains(QLatin1String("sleep")), 10000);
    QVERIFY(flushOutputProbe(controller->gateway()));
    const int hiddenTab = controller->windowToTabIndex().value(controller->windowIdForPane(paneId));
    attach.container->setCurrentIndex(hiddenTab == 0 ? 1 : 0, Qt::OtherFocusReason);
    QTRY_VERIFY(!session->views().first()->isVisible());

    // Allow the first periodic update and recovery to settle, then span two polls.
    QTest::qWait(2300);
    QSignalSpy attributes(session, &Session::sessionAttributeChanged);
    QTest::qWait(4300);
    QCOMPARE(attributes.count(), 0);

    const QString directory = m_tmuxTmpDir.path() + QStringLiteral("/idle metadata's directory\nsecond line");
    QVERIFY(QDir().mkpath(directory));
    QVERIFY(tmux({QStringLiteral("respawn-pane"),
                  QStringLiteral("-k"),
                  QStringLiteral("-t"),
                  pane,
                  QStringLiteral("-c"),
                  directory,
                  QStringLiteral("bash --norc --noprofile")}));
    QVERIFY(tmux({QStringLiteral("select-pane"), QStringLiteral("-t"), pane, QStringLiteral("-T"), QStringLiteral("changed while hidden")}));
    QTRY_COMPARE_WITH_TIMEOUT(session->currentWorkingDirectory(), directory, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(session->userTitle(), QStringLiteral("changed while hidden"), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(session->getDynamicTitle().contains(QLatin1String("bash")), 10000);
    auto snapshotMatches = [&] {
        for (const auto &window : controller->workspaceSnapshot().windows) {
            for (const auto &savedPane : window.panes) {
                if (savedPane.paneId == paneId) {
                    return savedPane.workingDirectory == directory;
                }
            }
        }
        return false;
    };
    QTRY_VERIFY_WITH_TIMEOUT(snapshotMatches(), 10000);

    // A temporary client transport stall must not lose a later refresh.
    auto *process = bridgeProcess(attach.bridge);
    QVERIFY(process);
    const QString pid = QString::number(process->processId());
    auto resume = qScopeGuard([&] {
        QProcess::execute(QStringLiteral("kill"), {QStringLiteral("-CONT"), pid});
    });
    QCOMPARE(QProcess::execute(QStringLiteral("kill"), {QStringLiteral("-STOP"), pid}), 0);
    QVERIFY(tmux({QStringLiteral("select-pane"), QStringLiteral("-t"), pane, QStringLiteral("-T"), QStringLiteral("changed during stall")}));
    QTest::qWait(2500);
    QCOMPARE(QProcess::execute(QStringLiteral("kill"), {QStringLiteral("-CONT"), pid}), 0);
    QTRY_COMPARE_WITH_TIMEOUT(session->userTitle(), QStringLiteral("changed during stall"), 10000);
    QVERIFY(flushOutputProbe(controller->gateway()));
    attach.container->setCurrentIndex(controller->windowToTabIndex().value(controller->windowIdForPane(paneId)), Qt::OtherFocusReason);
    QTRY_VERIFY(session->views().first()->isVisible());
    QTest::keyClicks(session->views().first(), QStringLiteral("printf METADATA_%s INPUT_OK; sleep 30"));
    QTest::keyClick(session->views().first(), Qt::Key_Return);
    QTRY_VERIFY_WITH_TIMEOUT(session->getAllDisplayedText(false).contains(QLatin1String("METADATA_INPUT_OK")), 10000);
}

void TmuxIntegrationTest::testDeepLayoutResize_data()
{
    QTest::addColumn<int>("depth");
    for (int depth : {4, 16, 32}) {
        QTest::newRow(qPrintable(QStringLiteral("depth-%1").arg(depth))) << depth;
    }
}

void TmuxIntegrationTest::testDeepLayoutResize()
{
    QFETCH(int, depth);
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 300"), tmuxPath, m_tmuxTmpDir.path(), ctx, 1023, 200);
    TmuxTestFixture::AttachResult attach;
    auto cleanup = qScopeGuard([&] {
        delete attach.mw.data();
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });
    auto tmux = [&](const QStringList &args, QString *out = nullptr) {
        return runOutputProbeTmux(tmuxPath, ctx, args, out);
    };
    QString pane;
    QVERIFY(tmux({QStringLiteral("list-panes"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-F"), QStringLiteral("#{pane_id}")}, &pane));
    pane = pane.trimmed();
    for (int i = 0; i < depth; ++i) {
        QVERIFY(tmux({QStringLiteral("split-window"),
                      QStringLiteral("-d"),
                      QStringLiteral("-b"),
                      i % 2 == 0 ? QStringLiteral("-h") : QStringLiteral("-v"),
                      QStringLiteral("-t"),
                      pane,
                      QStringLiteral("-l"),
                      QStringLiteral("2"),
                      QStringLiteral("sleep 300")}));
    }
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    attach.mw->resize(1600, 1000);
    attach.mw->show();
    attach.mw->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(attach.mw));
    auto *controller = attach.bridge->controller();
    QTRY_COMPARE_WITH_TIMEOUT(attach.mw->viewManager()->sessions().size(), depth + 1, 15000);
    auto *splitter = attach.container->viewSplitterAt(0);
    QVERIFY(splitter);
    auto paneWidth = [&] {
        QString width;
        if (!tmux({QStringLiteral("display-message"), QStringLiteral("-p"), QStringLiteral("-t"), QStringLiteral("%1"), QStringLiteral("#{pane_width}")},
                  &width)) {
            return -1;
        }
        return width.trimmed().toInt();
    };
    auto panesPresent = [&] {
        QString rows;
        if (!tmux({QStringLiteral("list-panes"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-F"), QStringLiteral("#{pane_id}")}, &rows)) {
            return false;
        }
        const auto panes = rows.trimmed().split(QLatin1Char('\n'));
        if (panes.size() != depth + 1) {
            return false;
        }
        for (const auto &id : panes) {
            auto *session = controller->sessionForPane(id.mid(1).toInt());
            if (!session || session->views().isEmpty()) {
                return false;
            }
        }
        return true;
    };
    QVERIFY(QTest::qWaitFor(panesPresent, 15000));
    QTest::qWait(500);
    for (const QSize size : {QSize(1400, 900), QSize(1600, 1000)}) {
        attach.mw->resize(size);
        // Native window-manager resize events and the debounced size
        // advertisement must finish before the next splitter interaction.
        QTest::qWait(300);
        controller->sendClientSize();
        QVERIFY(flushOutputProbe(controller->gateway()));
        QVERIFY(panesPresent());
    }

    // A changed server-side width proves tmux accepted the serialized nested
    // layout, including its dimensions, offsets and checksum.
    const int originalWidth = paneWidth();
    QVERIFY(originalWidth > 0);
    const auto before = splitter->sizes();
    QCOMPARE(before.size(), 2);
    splitter->setSizes({before[0] + 50, qMax(1, before[1] - 50)});
    QCoreApplication::processEvents();
    QVERIFY(splitter->sizes().first() > before.first());
    Q_EMIT splitter->splitterMoved(splitter->sizes().first(), 1);
    QVERIFY(flushOutputProbe(controller->gateway()));
    QTRY_VERIFY_WITH_TIMEOUT(paneWidth() > originalWidth, 15000);
    QVERIFY(panesPresent());
    for (auto *display : splitter->findChildren<TerminalDisplay *>()) {
        display->setFocus(Qt::MouseFocusReason);
        QCoreApplication::processEvents();
    }
    QVERIFY(tmux({QStringLiteral("resize-pane"), QStringLiteral("-Z"), QStringLiteral("-t"), pane}));
    QTRY_VERIFY_WITH_TIMEOUT(splitter->terminalMaximized(), 10000);
    QVERIFY(tmux({QStringLiteral("resize-pane"), QStringLiteral("-Z"), QStringLiteral("-t"), pane}));
    QTRY_VERIFY_WITH_TIMEOUT(!splitter->terminalMaximized(), 10000);
    QVERIFY(panesPresent());

    QElapsedTimer timer;
    timer.start();
    constexpr int iterations = 200;
    for (int i = 0; i < iterations; ++i) {
        controller->sendClientSize();
    }
    qInfo() << "nested layout traversal:" << depth << "levels," << timer.nsecsElapsed() / iterations << "ns/call";
}

void TmuxIntegrationTest::testColdRestoreSixPanesAndDashWindowName()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    QTemporaryDir socketDir;
    QVERIFY(socketDir.isValid());
    const QString socketPath = socketDir.path() + QStringLiteral("/cold-six-panes.sock");
    const QString sessionName = QStringLiteral("sixpanes");

    auto runTmux = [&](const QStringList &args, QString *stdoutOut = nullptr) -> bool {
        QProcess proc;
        proc.start(tmuxPath, QStringList{QStringLiteral("-S"), socketPath} + args);
        if (!proc.waitForFinished(5000)) {
            return false;
        }
        if (stdoutOut) {
            *stdoutOut = QString::fromUtf8(proc.readAllStandardOutput());
        }
        return proc.exitCode() == 0;
    };
    auto cleanup = qScopeGuard([&] {
        runTmux({QStringLiteral("kill-server")});
    });

    // Create a 6-pane window named "-zsh" (starts with '-' which previously
    // broke `rename-window` without `--`, and 6 panes previously hit
    // "create pane failed: pane too small" during cold restore at 80x24).
    QVERIFY(runTmux({QStringLiteral("-f"),
                     QStringLiteral("/dev/null"),
                     QStringLiteral("new-session"),
                     QStringLiteral("-d"),
                     QStringLiteral("-s"),
                     sessionName,
                     QStringLiteral("-x"),
                     QStringLiteral("160"),
                     QStringLiteral("-y"),
                     QStringLiteral("48"),
                     QStringLiteral("sleep 120")}));
    QVERIFY(runTmux({QStringLiteral("set-option"), QStringLiteral("-g"), QStringLiteral("automatic-rename"), QStringLiteral("off")}));
    QVERIFY(runTmux({QStringLiteral("rename-window"), QStringLiteral("-t"), sessionName + QStringLiteral(":0"), QStringLiteral("--"), QStringLiteral("-zsh")}));
    for (int i = 0; i < 5; ++i) {
        QVERIFY(runTmux(
            {QStringLiteral("split-window"), QStringLiteral("-d"), QStringLiteral("-t"), sessionName + QStringLiteral(":0"), QStringLiteral("sleep 120")}));
        QVERIFY(runTmux({QStringLiteral("select-layout"), QStringLiteral("-t"), sessionName + QStringLiteral(":0"), QStringLiteral("tiled")}));
    }

    auto *sourceMw = new MainWindow();
    QPointer<MainWindow> sourceGuard(sourceMw);
    auto *sourceBridge = new TmuxProcessBridge(sourceMw->viewManager(), sourceMw);
    QVERIFY(sourceBridge->start(tmuxPath,
                                {QStringLiteral("-S"), socketPath},
                                {QStringLiteral("new-session"), QStringLiteral("-A"), QStringLiteral("-s"), sessionName}));
    QTRY_VERIFY_WITH_TIMEOUT(sourceBridge->controller()->workspaceSnapshot().isValid() && sourceBridge->controller()->workspaceSnapshot().windows.size() == 1
                                 && sourceBridge->controller()->workspaceSnapshot().windows.first().panes.size() == 6,
                             15000);
    const TmuxWorkspaceSnapshot snapshot = sourceBridge->controller()->workspaceSnapshot();
    QCOMPARE(snapshot.windows.first().name, QStringLiteral("-zsh"));
    delete sourceGuard.data();

    // Simulate reboot: kill server and wait for it to stop accepting clients.
    runTmux({QStringLiteral("kill-server")});
    QTRY_VERIFY_WITH_TIMEOUT(!runTmux({QStringLiteral("list-sessions")}), 5000);
    QFile::remove(socketPath);

    // Cold restore into a fresh hidden window (default 80x24 in tmux).
    const QString launchToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto *restoredMw = new MainWindow();
    QPointer<MainWindow> restoredGuard(restoredMw);
    auto *restoredBridge = new TmuxProcessBridge(restoredMw->viewManager(), restoredMw);
    QVERIFY(restoredBridge->start(tmuxPath,
                                  {QStringLiteral("-S"), socketPath},
                                  {QStringLiteral("new-session"),
                                   QStringLiteral("-A"),
                                   QStringLiteral("-e"),
                                   QStringLiteral("KMUX_RESTORE_LAUNCH=") + launchToken,
                                   QStringLiteral("-s"),
                                   sessionName}));
    QTRY_VERIFY_WITH_TIMEOUT(restoredBridge->controller()->sessionId() >= 0 && restoredMw->viewManager()->activeContainer()->count() >= 1, 10000);

    bool done = false;
    QString err;
    TmuxController::WorkspaceRestoreResult result = TmuxController::WorkspaceRestoreResult::Failed;
    restoredBridge->controller()->restoreWorkspace(snapshot, launchToken, [&](TmuxController::WorkspaceRestoreResult r, const QString &e) {
        result = r;
        err = e;
        done = true;
    });
    QTRY_VERIFY_WITH_TIMEOUT(done, 20000);
    QCOMPARE(err, QString());
    QCOMPARE(result, TmuxController::WorkspaceRestoreResult::ColdRestore);

    QString panesOut;
    QVERIFY(runTmux({QStringLiteral("list-panes"), QStringLiteral("-s"), QStringLiteral("-t"), sessionName, QStringLiteral("-F"), QStringLiteral("#{pane_id}")},
                    &panesOut));
    QCOMPARE(panesOut.split(QLatin1Char('\n'), Qt::SkipEmptyParts).size(), 6);

    QString winNameOut;
    QVERIFY(runTmux({QStringLiteral("list-windows"), QStringLiteral("-t"), sessionName, QStringLiteral("-F"), QStringLiteral("#{window_name}")}, &winNameOut));
    QCOMPARE(winNameOut.trimmed(), QStringLiteral("-zsh"));

    delete restoredGuard.data();
}

void TmuxIntegrationTest::testPrefixPaletteShiftKeysAndEscapedBindings()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    // 1. Unit checks for Shift-modified special keys & BTab token mapping.
    QKeyEvent shiftUp(QEvent::KeyPress, Qt::Key_Up, Qt::ShiftModifier);
    QCOMPARE(TmuxPrefixPalette::keyEventToTmuxToken(&shiftUp), QStringLiteral("S-Up"));

    QKeyEvent ctrlShiftRight(QEvent::KeyPress, Qt::Key_Right, Qt::ControlModifier | Qt::ShiftModifier);
    QCOMPARE(TmuxPrefixPalette::keyEventToTmuxToken(&ctrlShiftRight), QStringLiteral("C-S-Right"));

    QKeyEvent backtab(QEvent::KeyPress, Qt::Key_Backtab, Qt::ShiftModifier);
    QCOMPARE(TmuxPrefixPalette::keyEventToTmuxToken(&backtab), QStringLiteral("BTab"));

    // 2. Integration check: escaped M-; binding and choose-tree -sZ flag ordering.
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("sleep 120"), tmuxPath, m_tmuxTmpDir.path(), ctx);
    auto cleanup = qScopeGuard([&] {
        TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
    });

    auto runTmux = [&](const QStringList &args) {
        QProcess p;
        p.start(tmuxPath, QStringList{QStringLiteral("-S"), ctx.socketPath} + args);
        return p.waitForFinished(5000) && p.exitCode() == 0;
    };
    QVERIFY(runTmux({QStringLiteral("bind-key"), QStringLiteral("-T"), QStringLiteral("prefix"), QStringLiteral("M-\\;"), QStringLiteral("last-pane")}));
    QVERIFY(runTmux({QStringLiteral("bind-key"), QStringLiteral("-T"), QStringLiteral("prefix"), QStringLiteral("C-\\"), QStringLiteral("split-window")}));
    QVERIFY(runTmux({QStringLiteral("bind-key"),
                     QStringLiteral("-T"),
                     QStringLiteral("prefix"),
                     QStringLiteral("s"),
                     QStringLiteral("choose-tree"),
                     QStringLiteral("-sZ")}));

    TmuxTestFixture::AttachResult attach;
    TmuxTestFixture::attachKonsole(tmuxPath, ctx, attach);
    auto *controller = attach.bridge->controller();
    QVERIFY(controller);

    QTRY_VERIFY_WITH_TIMEOUT(!controller->prefixBindings().isEmpty(), 10000);
    bool foundAltSemicolon = false;
    bool foundCtrlBackslash = false;
    for (const auto &b : controller->prefixBindings()) {
        if (b.keyToken == QLatin1String("M-;")) {
            foundAltSemicolon = true;
        }
        if (b.keyToken == QLatin1String("C-\\")) {
            foundCtrlBackslash = true;
        }
    }
    QVERIFY2(foundAltSemicolon, "parseBindKeyLine did not unescape \"M-;\" binding token to M-;");
    QVERIFY2(foundCtrlBackslash, "parseBindKeyLine did not unescape C-\\\\ binding token to C-\\");

    // Triggering `s` bound to `choose-tree -sZ` must open TmuxTreeSwitcher in
    // Sessions mode, and `w` bound to `choose-tree -wZ` must open Windows mode
    // (regardless of flag ordering inside the cluster).
    QList<TmuxPrefixBinding> paletteBindings = {
        {QStringLiteral("s"), QStringLiteral("choose-tree -sZ")},
        {QStringLiteral("w"), QStringLiteral("choose-tree -wZ")},
    };
    {
        auto *palette = new TmuxPrefixPalette(attach.mw->viewManager(), controller, paletteBindings);
        QPointer<TmuxPrefixPalette> paletteGuard(palette);
        QKeyEvent pressS(QEvent::KeyPress, Qt::Key_S, Qt::NoModifier, QStringLiteral("s"));
        QCoreApplication::sendEvent(palette, &pressS);

        TmuxTreeSwitcher *switcher = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((switcher = attach.mw->findChild<TmuxTreeSwitcher *>()) != nullptr, 5000);
        QCOMPARE(switcher->initialMode(), TmuxTreeSwitcher::InitialMode::Sessions);
        delete switcher;
        QTRY_VERIFY_WITH_TIMEOUT(!paletteGuard, 5000);
    }
    {
        auto *palette = new TmuxPrefixPalette(attach.mw->viewManager(), controller, paletteBindings);
        QPointer<TmuxPrefixPalette> paletteGuard(palette);
        QKeyEvent pressW(QEvent::KeyPress, Qt::Key_W, Qt::NoModifier, QStringLiteral("w"));
        QCoreApplication::sendEvent(palette, &pressW);

        TmuxTreeSwitcher *switcher = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((switcher = attach.mw->findChild<TmuxTreeSwitcher *>()) != nullptr, 5000);
        QCOMPARE(switcher->initialMode(), TmuxTreeSwitcher::InitialMode::Windows);
        delete switcher;
        QTRY_VERIFY_WITH_TIMEOUT(!paletteGuard, 5000);
    }
}

void TmuxIntegrationTest::testRshProcessUnregistersVirtualSession()
{
    const int beforeCount = SessionManager::instance()->sessions().size();
    {
        TmuxRshProcess rsh(QStringLiteral("ssh example.invalid"), false);
        QCOMPARE(SessionManager::instance()->sessions().size(), beforeCount + 1);
    }
    // After ~TmuxRshProcess(), SessionManager must NOT retain a dangling pointer.
    QCOMPARE(SessionManager::instance()->sessions().size(), beforeCount);
    QCoreApplication::processEvents();
    QCOMPARE(SessionManager::instance()->sessions().size(), beforeCount);
}

QTEST_MAIN(TmuxIntegrationTest)

#include "moc_TmuxIntegrationTest.cpp"
