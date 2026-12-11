/*
    SPDX-FileCopyrightText: 2026 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "TmuxGatewayTest.h"

#include <QSignalSpy>
#include <QTest>

#include "../tmux/TmuxGateway.h"

using namespace Konsole;

void TmuxGatewayTest::testNotificationInsideServerOriginatedBlockIsRouted()
{
    // Repro for the dropped-notification bug. When tmux starts (or in any
    // other server-originated %begin/%end where no kmux command is queued),
    // tmux may interleave notifications inside the block — e.g. when
    // `new-session -A` triggers `%session-changed` as a side effect of the
    // server creating the session, and that arrives between %begin and
    // %end of an unrelated server-originated block.
    //
    // The gateway used to silently drop every non-%end line in a
    // server-originated block. That meant %session-changed never reached
    // the controller, _sessionId stayed -1, and downstream
    // %session-window-changed handling early-returned on the sessionId
    // mismatch — producing the "tab switch silently no-ops" symptom.
    TmuxGateway gateway([](const QByteArray &) {});

    QSignalSpy sessionChangedSpy(&gateway, &TmuxGateway::sessionChanged);
    QVERIFY(sessionChangedSpy.isValid());

    // Server-originated block (no pending commands when %begin arrives →
    // gateway flags it server-originated). Flag field "0" makes it
    // explicit; the no-pending-command path would also do it.
    gateway.processLine("%begin 1779000000 1 0");
    gateway.processLine("%session-changed $7 main");
    gateway.processLine("%end 1779000000 1 0");

    QCOMPARE(sessionChangedSpy.count(), 1);
    QCOMPARE(sessionChangedSpy.first().at(0).toInt(), 7);
    QCOMPARE(sessionChangedSpy.first().at(1).toString(), QStringLiteral("main"));
}

void TmuxGatewayTest::testNotificationOutsideAnyBlockIsRouted()
{
    // Baseline: notifications outside any %begin/%end block must reach
    // their signal. This is the always-worked path; we assert it so the
    // fix to the inside-block path doesn't accidentally break it.
    TmuxGateway gateway([](const QByteArray &) {});

    QSignalSpy spy(&gateway, &TmuxGateway::sessionChanged);
    gateway.processLine("%session-changed $3 other");

    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.first().at(0).toInt(), 3);
    QCOMPARE(spy.first().at(1).toString(), QStringLiteral("other"));
}

void TmuxGatewayTest::testExtendedOutputParsedAsOutput()
{
    // Once a control client sets the pause-after flag, tmux replaces %output
    // with %extended-output (inserting an "age" field before a " : " delimiter).
    // The gateway must treat it as pane output and decode the value after the
    // delimiter — otherwise enabling flow control makes kmux blind to all pane
    // output. The value is octal-escaped exactly like %output.
    TmuxGateway gateway([](const QByteArray &) {});

    QSignalSpy spy(&gateway, &TmuxGateway::outputReceived);
    QVERIFY(spy.isValid());

    gateway.processLine("%extended-output %3 0 : hello\\015\\012");

    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.first().at(0).toInt(), 3);
    QCOMPARE(spy.first().at(1).toByteArray(), QByteArray("hello\r\n"));
}

void TmuxGatewayTest::testSubscriptionChangedParsed()
{
    TmuxGateway gateway([](const QByteArray &) { });

    QSignalSpy spy(&gateway, &TmuxGateway::subscriptionChanged);
    QVERIFY(spy.isValid());

    gateway.processLine("%subscription-changed kmux-window-order $7 @12 3 - : index 3");

    QCOMPARE(spy.count(), 1);
    const QList<QVariant> arguments = spy.takeFirst();
    QCOMPARE(arguments.at(0).toString(), QStringLiteral("kmux-window-order"));
    QCOMPARE(arguments.at(1).toInt(), 7);
    QCOMPARE(arguments.at(2).toInt(), 12);
    QCOMPARE(arguments.at(3).toInt(), 3);
    QCOMPARE(arguments.at(4).toInt(), -1);
    QCOMPARE(arguments.at(5).toString(), QStringLiteral("index 3"));
}

void TmuxGatewayTest::testResponseInsideClientOriginatedBlockIsCaptured()
{
    // Make sure routing notifications inside server-originated blocks
    // didn't break the client-originated body capture: command responses
    // (non-%-prefixed lines and even %-prefixed text that's part of a
    // response payload) must still accumulate into the command response.
    TmuxGateway gateway([](const QByteArray &) {});

    bool fired = false;
    QString got;
    TmuxCommand cmd(QStringLiteral("display-message"));
    gateway.sendCommand(cmd, [&](bool ok, const QString &response) {
        fired = true;
        got = response;
        Q_UNUSED(ok);
    });

    // tmux replies with a client-originated block (flags=1). Body is plain
    // data — even though it starts with `%` it's the literal pane title,
    // not a notification. The gateway must not reroute it to
    // handleNotification.
    gateway.processLine("%begin 1779000000 1 1");
    gateway.processLine("hello world");
    gateway.processLine("%end 1779000000 1 1");

    QVERIFY(fired);
    QCOMPARE(got, QStringLiteral("hello world"));
}

void TmuxGatewayTest::testLeadingBlankResponseLinesAreKept()
{
    // capture-pane of a screen whose top rows are blank (Claude Code leaves
    // row 0 empty) starts its response with empty lines. They are rows of the
    // screen: dropping them lands every row below that many rows too high.
    TmuxGateway gateway([](const QByteArray &) { });

    QString got;
    gateway.sendCommand(TmuxCommand(QStringLiteral("capture-pane")), [&](bool, const QString &response) {
        got = response;
    });

    gateway.processLine("%begin 1779000000 1 1");
    gateway.processLine("");
    gateway.processLine("");
    gateway.processLine("row 2");
    gateway.processLine("");
    gateway.processLine("row 4");
    gateway.processLine("%end 1779000000 1 1");

    QCOMPARE(got, QStringLiteral("\n\nrow 2\n\nrow 4"));
}

void TmuxGatewayTest::testUnresponsiveFiresWhenCommandUnanswered()
{
    // A command that never gets its %begin/%end within the timeout marks the
    // control link unresponsive — the "ssh silently hung" case that produces
    // no EOF and so isn't caught by the bridge's process-exit teardown.
    TmuxGateway gateway([](const QByteArray &) {});
    gateway.setCommandTimeoutMs(50);
    QSignalSpy spy(&gateway, &TmuxGateway::unresponsive);
    QVERIFY(spy.isValid());

    gateway.sendCommand(TmuxCommand(QStringLiteral("display-message")));
    QVERIFY(spy.wait(2000));
    QCOMPARE(spy.count(), 1);
}

void TmuxGatewayTest::testReplyBeforeTimeoutStaysResponsive()
{
    // A command answered before the deadline must NOT trip the detector.
    TmuxGateway gateway([](const QByteArray &) {});
    gateway.setCommandTimeoutMs(300);
    QSignalSpy spy(&gateway, &TmuxGateway::unresponsive);

    gateway.sendCommand(TmuxCommand(QStringLiteral("display-message")));
    // Client-originated reply (flags bit 0 set) for command id 7.
    gateway.processLine("%begin 1700000000 7 1");
    gateway.processLine("hello");
    gateway.processLine("%end 1700000000 7 1");

    QVERIFY(!spy.wait(600));
    QCOMPARE(spy.count(), 0);
}

void TmuxGatewayTest::testIdleLinkNeverUnresponsive()
{
    // With no command outstanding the detector is disarmed — an idle link is
    // never flagged (matching iTerm2: only outstanding commands are timed).
    TmuxGateway gateway([](const QByteArray &) {});
    gateway.setCommandTimeoutMs(50);
    QSignalSpy spy(&gateway, &TmuxGateway::unresponsive);

    QVERIFY(!spy.wait(300));
    QCOMPARE(spy.count(), 0);
}

void TmuxGatewayTest::testActivityRecoversFromUnresponsive()
{
    // After going unresponsive, any line from the server resumes the link and
    // emits responsive() (so a UI prompt can dismiss itself).
    TmuxGateway gateway([](const QByteArray &) {});
    gateway.setCommandTimeoutMs(50);
    QSignalSpy unspy(&gateway, &TmuxGateway::unresponsive);
    QSignalSpy respy(&gateway, &TmuxGateway::responsive);

    gateway.sendCommand(TmuxCommand(QStringLiteral("display-message")));
    QVERIFY(unspy.wait(2000));
    QCOMPARE(unspy.count(), 1);

    // A reply block arrives late — the link is alive again.
    gateway.processLine("%begin 1700000000 7 1");
    QCOMPARE(respy.count(), 1);
}

void TmuxGatewayTest::testUnresponsiveFiresDespitePeriodicResends()
{
    // Regression: the deadline must measure time since the last *server reply*,
    // not since our last *send*. kmux re-sends a pane-title refresh every ~2s;
    // the production timeout is 5s. If sending a command restarted the deadline,
    // each refresh (interval < timeout) would push it back forever and a dead
    // link would never be flagged — which is exactly what happened when wifi was
    // turned off and no banner appeared.
    //
    // Reproduce with a timeout SHORTER than the test would otherwise need but
    // LONGER than the resend cadence: resend every 100ms with NO server reply,
    // and a 300ms timeout. With the restart-on-send bug, unresponsive() never
    // fires; correctly, it fires ~300ms after the first send because nothing
    // from the server has reset the deadline.
    TmuxGateway gateway([](const QByteArray &) {});
    gateway.setCommandTimeoutMs(300);
    QSignalSpy spy(&gateway, &TmuxGateway::unresponsive);
    QVERIFY(spy.isValid());

    gateway.sendCommand(TmuxCommand(QStringLiteral("list-panes")));
    for (int i = 0; i < 8 && spy.count() == 0; ++i) {
        QTest::qWait(100); // < 300ms timeout: a resend-restart would defeat detection
        gateway.sendCommand(TmuxCommand(QStringLiteral("list-panes")));
    }
    QVERIFY2(spy.count() >= 1, "unresponsive() never fired while commands kept being re-sent without replies");
}

void TmuxGatewayTest::testChangingTimeoutRearmsOutstandingCommand()
{
    TmuxGateway gateway([](const QByteArray &) { });
    QSignalSpy spy(&gateway, &TmuxGateway::unresponsive);
    QVERIFY(spy.isValid());

    // Sending first arms the production 5s deadline. Lowering the timeout must
    // replace that active deadline, which integration tests and runtime tuning
    // rely on when a command is already outstanding.
    gateway.sendCommand(TmuxCommand(QStringLiteral("display-message")));
    gateway.setCommandTimeoutMs(50);

    QVERIFY(spy.wait(1000));
    QCOMPARE(spy.count(), 1);
}

void TmuxGatewayTest::testSendKeysHandlesTruncatedAndInvalidUtf8()
{
    QList<QByteArray> sent;
    TmuxGateway gateway([&](const QByteArray &data) {
        sent.append(data);
    });

    // Previously any truncated/invalid UTF-8 lead byte (>= 0xC0) looped forever
    // sending empty `send-keys -l -t %0 ` commands until OOM.
    gateway.sendKeys(0, QByteArray("\xC3"));
    gateway.sendKeys(0, QByteArray("abc\xC3 "));
    gateway.sendKeys(0, QByteArray("\xC0\xAF\xED\xA0\x80\xF4\x90\x80\x80"));
    gateway.sendKeys(0, QByteArray("ok\xD0\xBF\xD1\x80\xC3")); // valid Cyrillic + trailing truncated lead byte

    QVERIFY(sent.size() > 0 && sent.size() < 20);
    for (const QByteArray &line : sent) {
        QVERIFY2(!line.trimmed().endsWith("-l -t %0"), line.constData());
    }
    bool sawRawHexC3 = false;
    bool sawValidCyrillicLiteral = false;
    for (const QByteArray &line : sent) {
        if (line.contains("send-keys -H -t %0 c3")) {
            sawRawHexC3 = true;
        }
        if (line.contains("send-keys -l -t %0 ok\xD0\xBF\xD1\x80")) {
            sawValidCyrillicLiteral = true;
        }
    }
    QVERIFY(sawRawHexC3);
    QVERIFY(sawValidCyrillicLiteral);
}

void TmuxGatewayTest::testSendKeysPreservesCtrlJAndCtrlH()
{
    QList<QByteArray> sent;
    TmuxGateway gateway([&](const QByteArray &data) {
        sent.append(data);
    });

    gateway.sendKeys(0, QByteArray("\n")); // Ctrl+J
    gateway.sendKeys(0, QByteArray("\r")); // Enter
    gateway.sendKeys(0, QByteArray("\x08")); // Ctrl+H
    gateway.sendKeys(0, QByteArray("\x7f")); // Backspace

    QCOMPARE(sent.size(), 4);
    QCOMPARE(sent[0].trimmed(), QByteArray("send-keys -t %0 0xa"));
    QCOMPARE(sent[1].trimmed(), QByteArray("send-keys -t %0 Enter"));
    QCOMPARE(sent[2].trimmed(), QByteArray("send-keys -t %0 0x8"));
    QCOMPARE(sent[3].trimmed(), QByteArray("send-keys -t %0 BSpace"));
}

void TmuxGatewayTest::testResponsePayloadPreservesMismatchedEndAndErrorLines()
{
    TmuxGateway gateway([](const QByteArray &) { });

    bool okResult = false;
    QString got;
    bool exitFired = false;
    connect(&gateway, &TmuxGateway::exitReceived, this, [&](const QString &) {
        exitFired = true;
    });

    gateway.sendCommand(TmuxCommand(QStringLiteral("capture-pane")), [&](bool ok, const QString &response) {
        okResult = ok;
        got = response;
    });

    gateway.processLine("%begin 1779000000 5 1");
    gateway.processLine("%error build failed");
    gateway.processLine("%end 1779000000 99 1");
    gateway.processLine("%exit");
    gateway.processLine("%end 1779000000 5 1");

    QVERIFY(okResult);
    QVERIFY(!exitFired);
    QCOMPARE(got, QStringLiteral("%error build failed\n%end 1779000000 99 1\n%exit"));
}

void TmuxGatewayTest::testFinishCommandIsReentrantSafe()
{
    TmuxGateway gateway([](const QByteArray &) { });

    QString firstResp;
    QString secondResp;
    gateway.sendCommand(TmuxCommand(QStringLiteral("display-message")), [&](bool ok, const QString &resp) {
        QVERIFY(ok);
        firstResp = resp;
        // Re-enter processLine while inside the first command's callback.
        gateway.processLine("%begin 1779000001 2 1");
        gateway.processLine("second-reply");
        gateway.processLine("%end 1779000001 2 1");
    });
    gateway.sendCommand(TmuxCommand(QStringLiteral("display-message")), [&](bool ok, const QString &resp) {
        QVERIFY(ok);
        secondResp = resp;
    });

    gateway.processLine("%begin 1779000000 1 1");
    gateway.processLine("first-reply");
    gateway.processLine("%end 1779000000 1 1");

    QCOMPARE(firstResp, QStringLiteral("first-reply"));
    QCOMPARE(secondResp, QStringLiteral("second-reply"));
}

void TmuxGatewayTest::testExitFailsPendingCallbacksAndClientSessionSpaces()
{
    TmuxGateway gateway([](const QByteArray &) { });

    // %client-session-changed must preserve spaces in the session name.
    QSignalSpy clientSpy(&gateway, &TmuxGateway::clientSessionChanged);
    gateway.processLine("%client-session-changed /dev/pts/1 $2 my work session");
    QCOMPARE(clientSpy.count(), 1);
    QCOMPARE(clientSpy.first().at(0).toString(), QStringLiteral("/dev/pts/1"));
    QCOMPARE(clientSpy.first().at(1).toInt(), 2);
    QCOMPARE(clientSpy.first().at(2).toString(), QStringLiteral("my work session"));

    // %exit-extra must not match %exit.
    QSignalSpy exitSpy(&gateway, &TmuxGateway::exitReceived);
    gateway.processLine("%exit-extra foo");
    QCOMPARE(exitSpy.count(), 0);

    // Real %exit must fail queued callbacks rather than dropping them.
    bool cbCalled = false;
    bool cbOk = true;
    gateway.sendCommand(TmuxCommand(QStringLiteral("list-windows")), [&](bool ok, const QString &) {
        cbCalled = true;
        cbOk = ok;
    });
    gateway.processLine("%exit server exited");
    QCOMPARE(exitSpy.count(), 1);
    QVERIFY(cbCalled);
    QVERIFY(!cbOk);
}

QTEST_MAIN(TmuxGatewayTest)

#include "moc_TmuxGatewayTest.cpp"
