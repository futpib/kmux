/*
    SPDX-FileCopyrightText: 2025 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "TmuxPaneStateRecoveryTest.h"

#include <QProcess>
#include <QTemporaryDir>
#include <QTest>

#include "../Emulation.h"
#include "../Screen.h"
#include "../ScreenWindow.h"
#include "../Vt102Emulation.h"
#include "../session/VirtualSession.h"
#include "../tmux/TmuxGateway.h"
#include "../tmux/TmuxPaneManager.h"
#include "../tmux/TmuxPaneStateRecovery.h"
#include "TmuxTestFixture.h"

#include <QRegularExpression>

using namespace Konsole;

// Helper: simulate what handleCapturePaneResponse does (plain text, no escape sequences)
static void injectCapturePaneResponse(VirtualSession *session, const QString &response)
{
    const QStringList lines = response.split(QLatin1Char('\n'));
    for (int i = 0; i < lines.size(); ++i) {
        QByteArray lineData = lines[i].toUtf8();
        if (i < lines.size() - 1) {
            lineData.append("\r\n");
        }
        session->injectData(lineData.constData(), lineData.size());
    }
}

// Helper: read all visible text from a VirtualSession's screen
static QString readScreenText(VirtualSession *session)
{
    ScreenWindow *window = session->emulation()->createWindow();
    Screen *screen = window->screen();

    int lines = screen->getLines();
    int columns = screen->getColumns();

    screen->setSelectionStart(0, 0, false);
    screen->setSelectionEnd(columns, lines - 1, false);
    QString text = screen->selectedText(Screen::PlainText);
    // Don't delete window — Emulation::~Emulation owns it via _windows list
    return text;
}

void TmuxPaneStateRecoveryTest::testCapturePaneContentRecovery()
{
    auto *session = new VirtualSession();

    // capture-pane without -e produces plain text
    QString response = QStringLiteral("$ echo hello\nhello\n$");

    injectCapturePaneResponse(session, response);

    QString screenText = readScreenText(session);

    QVERIFY2(screenText.contains(QStringLiteral("$ echo hello")),
             qPrintable(QStringLiteral("Screen should contain '$ echo hello', got: ") + screenText));
    QVERIFY2(screenText.contains(QStringLiteral("hello")),
             qPrintable(QStringLiteral("Screen should contain 'hello', got: ") + screenText));

    delete session;
}

void TmuxPaneStateRecoveryTest::testCapturePaneWithEscapeSequences()
{
    // capture-pane without -e strips escape sequences. The text content
    // (user@host, ~/code, etc.) is preserved as plain text.
    auto *session = new VirtualSession();

    QString response = QStringLiteral("user@host ~/code $ echo hello\nhello\nuser@host ~/code $");

    injectCapturePaneResponse(session, response);

    QString screenText = readScreenText(session);

    QVERIFY2(screenText.contains(QStringLiteral("user@host")),
             qPrintable(QStringLiteral("Screen should contain 'user@host', got: ") + screenText));
    QVERIFY2(screenText.contains(QStringLiteral("~/code")),
             qPrintable(QStringLiteral("Screen should contain '~/code', got: ") + screenText));
    QVERIFY2(screenText.contains(QStringLiteral("echo hello")),
             qPrintable(QStringLiteral("Screen should contain 'echo hello', got: ") + screenText));

    delete session;
}

void TmuxPaneStateRecoveryTest::testCapturePaneRealisticPrompt()
{
    // Simulate a realistic multi-line prompt as captured without -e
    auto *session = new VirtualSession();

    QString response = QStringLiteral("[15:25:11] [user@host ~/code/project] bash 5.3.9(1)-release  \xe2\x86\x92\ncommand output here\n[15:25:15] [user@host ~/code/project] bash 5.3.9(1)-release  \xe2\x86\x92");

    injectCapturePaneResponse(session, response);

    QString screenText = readScreenText(session);

    QVERIFY2(screenText.contains(QStringLiteral("user@host")),
             qPrintable(QStringLiteral("Screen should contain 'user@host', got: ") + screenText));
    QVERIFY2(screenText.contains(QStringLiteral("command output here")),
             qPrintable(QStringLiteral("Screen should contain 'command output here', got: ") + screenText));
    // Note: the → (U+2192) character may render differently depending on
    // the emulation's character width handling, so we just verify the
    // surrounding text is present.

    delete session;
}

void TmuxPaneStateRecoveryTest::testCapturePaneWideMismatch()
{
    // Default screen is 80x40; inject content from a wider (200-col) pane
    auto *session = new VirtualSession();

    QString longLine = QStringLiteral("START_MARKER ");
    while (longLine.size() < 200) {
        longLine += QLatin1Char('x');
    }
    longLine += QStringLiteral(" END_MARKER");

    QString response = longLine + QStringLiteral("\nsecond_line");

    injectCapturePaneResponse(session, response);

    QString screenText = readScreenText(session);

    QVERIFY2(screenText.contains(QStringLiteral("START_MARKER")),
             qPrintable(QStringLiteral("Screen should contain 'START_MARKER', got: ") + screenText));
    QVERIFY2(screenText.contains(QStringLiteral("second_line")),
             qPrintable(QStringLiteral("Screen should contain 'second_line', got: ") + screenText));

    delete session;
}

void TmuxPaneStateRecoveryTest::testCapturePaneFromRealTmux()
{
    const QString tmuxPath = TmuxTestFixture::findTmuxOrSkip();
    if (tmuxPath.isEmpty()) {
        QSKIP("tmux command not found.");
    }

    QTemporaryDir socketDir;
    QVERIFY(socketDir.isValid());

    // Create a detached tmux session with known dimensions.
    TmuxTestFixture::SessionContext ctx;
    TmuxTestFixture::setupSinglePane(QStringLiteral("cat"), tmuxPath, socketDir.path(), ctx, 80, 24);

    // Send known text to the pane via send-keys
    QProcess sendKeys;
    sendKeys.start(tmuxPath,
                   {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("send-keys"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("CAPTURE_TEST_MARKER"), QStringLiteral("Enter")});
    QVERIFY(sendKeys.waitForFinished(5000));
    QCOMPARE(sendKeys.exitCode(), 0);

    // Small delay to let the text appear
    QTest::qWait(200);

    // Capture pane content WITHOUT -e (matching our code: capture-pane -p -J -S -)
    QProcess capture;
    capture.start(tmuxPath,
                  {QStringLiteral("-S"), ctx.socketPath, QStringLiteral("capture-pane"), QStringLiteral("-p"), QStringLiteral("-J"), QStringLiteral("-t"), ctx.sessionName, QStringLiteral("-S"), QStringLiteral("-")});
    QVERIFY(capture.waitForFinished(5000));
    QCOMPARE(capture.exitCode(), 0);

    QByteArray captureOutput = capture.readAllStandardOutput();
    QString captureText = QString::fromUtf8(captureOutput);

    // Inject into a VirtualSession
    auto *session = new VirtualSession();
    session->emulation()->setImageSize(24, 80);

    injectCapturePaneResponse(session, captureText);

    QString screenText = readScreenText(session);
    QVERIFY2(screenText.contains(QStringLiteral("CAPTURE_TEST_MARKER")),
             qPrintable(QStringLiteral("Screen should contain 'CAPTURE_TEST_MARKER', got: ") + screenText));

    delete session;

    // Cleanup tmux session
    TmuxTestFixture::killTmuxSession(tmuxPath, ctx);
}

void TmuxPaneStateRecoveryTest::testRecoveryResetsStaleModesAndClearsScrollback()
{
    QList<QByteArray> sentCommands;
    TmuxGateway gateway([&](const QByteArray &data) {
        sentCommands.append(data);
    });
    TmuxPaneManager paneManager(&gateway);
    TmuxPaneStateRecovery recovery(&gateway, &paneManager);

    auto *session = qobject_cast<VirtualSession *>(paneManager.createPaneSession(0));
    QVERIFY(session);
    session->emulation()->setImageSize(24, 80);

    // Put the live session into a dirty TUI state: primary scrollback + alt screen
    // + mouse SGR + app cursor + Kitty keyboard mode.
    const QByteArray dirty("OLD_SCROLLBACK_LINE\r\n\033[?1049h\033[?1006h\033[?1000h\033[?1h\033[>5uALT_SCREEN_TEXT");
    session->injectData(dirty.constData(), dirty.size());
    auto *vt = qobject_cast<Vt102Emulation *>(session->emulation());
    QVERIFY(vt);
    QVERIFY(!vt->kittyKeyboardState().isEmpty());

    // Drain the set-option command emitted by kittyKeyboardStateChanged above.
    const int preQueryCommands = sentCommands.size();
    for (int i = 0; i < preQueryCommands; ++i) {
        gateway.processLine(QByteArray("%begin 1779000000 ") + QByteArray::number(i) + " 1");
        gateway.processLine(QByteArray("%end 1779000000 ") + QByteArray::number(i) + " 1");
    }

    // Now simulate recovery after the TUI exited while disconnected: tmux reports
    // alternate_on=0, default modes, empty Kitty keyboard state, and clean shell output.
    recovery.queryPaneStates(0);
    QCOMPARE(sentCommands.size(), preQueryCommands + 1);
    const QString listCmd = QString::fromUtf8(sentCommands.last());
    QRegularExpression fsRe(QStringLiteral("__KMUX_FS_[0-9a-f]{8}__"));
    QRegularExpression rsRe(QStringLiteral("__KMUX_RS_[0-9a-f]{8}__"));
    const QString fs = fsRe.match(listCmd).captured(0);
    const QString rs = rsRe.match(listCmd).captured(0);
    QVERIFY(!fs.isEmpty() && !rs.isEmpty());

    const QString stateRow =
        QStringList{
            QStringLiteral("%0"), // pane_id
            QStringLiteral("0"), // alternate_on
            QStringLiteral("2"), // cursor_x
            QStringLiteral("0"), // cursor_y
            QStringLiteral("0"), // scroll_region_upper
            QStringLiteral("23"), // scroll_region_lower
            QStringLiteral("1"), // cursor_flag
            QStringLiteral("0"), // insert_flag
            QStringLiteral("0"), // keypad_cursor_flag
            QStringLiteral("0"), // keypad_flag
            QStringLiteral("1"), // wrap_flag
            QStringLiteral("0"), // mouse_standard_flag
            QStringLiteral("0"), // mouse_button_flag
            QStringLiteral("0"), // mouse_any_flag
            QStringLiteral("0"), // mouse_sgr_flag
            QString(), // @kmux-kitty-keyboard-state
        }
            .join(fs)
        + rs;

    gateway.processLine("%begin 1779000000 1 1");
    gateway.processLine(stateRow.toUtf8());
    gateway.processLine("%end 1779000000 1 1");

    recovery.setPaneDimensions(0, 80, 24);
    recovery.capturePaneHistory(0);
    gateway.processLine("%begin 1779000000 2 1");
    gateway.processLine("FRESH_RECOVERED_PROMPT");
    gateway.processLine("%end 1779000000 2 1");

    QVERIFY2(vt->kittyKeyboardState().isEmpty(), qPrintable(vt->kittyKeyboardState()));
    const QString text = readScreenText(session);
    QVERIFY2(text.contains(QStringLiteral("FRESH_RECOVERED_PROMPT")), qPrintable(text));
    QVERIFY2(!text.contains(QStringLiteral("ALT_SCREEN_TEXT")), qPrintable(text));
    QVERIFY2(!text.contains(QStringLiteral("OLD_SCROLLBACK_LINE")), qPrintable(text));

    // Also verify clear() resets pending capture state.
    recovery.capturePaneHistory(0);
    QVERIFY(recovery.isPendingCapture(0));
    recovery.clear();
    QVERIFY(!recovery.isPendingCapture(0));

    paneManager.destroyAllPaneSessions();
}

QTEST_GUILESS_MAIN(TmuxPaneStateRecoveryTest)

#include "moc_TmuxPaneStateRecoveryTest.cpp"
