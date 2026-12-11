/*
    SPDX-FileCopyrightText: 2025 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "TmuxGateway.h"

#include "Emulation.h"
#include "TmuxCommand.h"

#include <QLoggingCategory>
#include <QTimer>

Q_LOGGING_CATEGORY(KonsoleTmuxGateway, "konsole.tmux.gateway", QtWarningMsg)

namespace Konsole
{

TmuxGateway::TmuxGateway(WriteCallback writeCallback, QObject *parent)
    : QObject(parent)
    , _writeCallback(std::move(writeCallback))
{
    _commandTimeoutTimer = new QTimer(this);
    _commandTimeoutTimer->setSingleShot(true);
    connect(_commandTimeoutTimer, &QTimer::timeout, this, &TmuxGateway::onCommandTimeout);
}

void TmuxGateway::processLine(const QByteArray &line)
{
    if (_exited) {
        return;
    }

    // Any line from the server is proof of life: recover from unresponsive and
    // push the command deadline out.
    noteServerActivity();

    if (_inResponseBlock) {
        // Match %end/%error by full %begin identity:
        // "%end <timestamp> <command_number> [<flags>]" or "%error <timestamp> <command_number> [<flags>]"
        // If any present field doesn't match the open block, treat the line as
        // response payload (e.g., capture-pane output containing "%end ...").
        if (line.startsWith("%end ") || line.startsWith("%error ")) {
            const bool success = line.startsWith("%end ");
            const QList<QByteArray> parts = line.mid(success ? 5 : 7).split(' ');
            bool tsOk = false;
            const qint64 endTs = !parts.isEmpty() ? parts[0].toLongLong(&tsOk) : -1;
            bool numOk = false;
            const qint64 endNum = parts.size() >= 2 ? parts[1].toLongLong(&numOk) : -1;
            bool flagsOk = false;
            const int endFlags = parts.size() >= 3 ? parts[2].toInt(&flagsOk) : -1;

            const bool tsMatches = tsOk && endTs == _currentCommand.commandTimestamp;
            const bool numMatches =
                (_currentCommand.commandNumber < 0) ? (parts.size() < 2) : (parts.size() >= 2 && numOk && endNum == _currentCommand.commandNumber);
            const bool flagsMatches =
                (_currentCommand.commandFlags < 0) ? (parts.size() <= 2) : (parts.size() == 3 && flagsOk && endFlags == _currentCommand.commandFlags);

            if (tsMatches && numMatches && flagsMatches && parts.size() <= 3) {
                finishCurrentCommand(success);
                return;
            }
        }
        // tmux can interleave notifications (%session-changed,
        // %window-add, etc.) inside server-originated blocks as
        // side-effects of whatever caused the block (e.g. `new-session
        // -A` emitting %session-changed). Route them to the handler so
        // controller state stays in sync; without this, %session-changed
        // gets dropped, _sessionId stays -1, and follow-up
        // %session-window-changed events silently no-op on the mismatch.
        // Inside client-originated blocks the body is opaque payload —
        // even lines that happen to start with `%` are response data,
        // not notifications.
        if (_serverOriginated && line.startsWith("%")) {
            handleNotification(line);
            return;
        }
        // Accumulate response data. Separate by line count, not by whether
        // the response is still empty: a body that starts with blank lines
        // (capture-pane of a screen whose top rows are empty) must keep them,
        // or every row below lands that many rows too high.
        if (!_serverOriginated) {
            if (_currentCommand.responseLines++ > 0) {
                _currentCommand.response += QLatin1Char('\n');
            }
            _currentCommand.response += QString::fromUtf8(line);
        }
        return;
    }

    if (line.startsWith("%begin ")) {
        // The first %begin proves the tmux server is alive and
        // responding.  Emit ready() so the controller can initialize.
        if (!_ready) {
            _ready = true;
            Q_EMIT ready();
        }

        // Format: %begin <timestamp> <command_number> [<flags>]
        QList<QByteArray> parts = line.mid(7).split(' ');
        qint64 commandTimestamp = -1;
        qint64 commandNumber = -1;
        int commandFlags = -1;
        bool clientOriginated = true;
        if (!parts.isEmpty()) {
            bool ok = false;
            commandTimestamp = parts[0].toLongLong(&ok);
            if (!ok) {
                commandTimestamp = -1;
            }
        }
        if (parts.size() >= 2) {
            bool ok = false;
            commandNumber = parts[1].toLongLong(&ok);
            if (!ok) {
                commandNumber = -1;
            }
        }
        if (parts.size() >= 3) {
            bool ok = false;
            int flags = parts[2].toInt(&ok);
            if (ok) {
                commandFlags = flags;
                clientOriginated = (flags & 0x01) != 0;
            }
        }

        if (!clientOriginated || _pendingCommands.isEmpty()) {
            // Server-originated command; track ID but ignore response
            _inResponseBlock = true;
            _serverOriginated = true;
            _currentCommand = PendingCommand();
            _currentCommand.commandTimestamp = commandTimestamp;
            _currentCommand.commandNumber = commandNumber;
            _currentCommand.commandFlags = commandFlags;
            return;
        }
        _currentCommand = _pendingCommands.dequeue();
        _currentCommand.commandTimestamp = commandTimestamp;
        _currentCommand.commandNumber = commandNumber;
        _currentCommand.commandFlags = commandFlags;
        _inResponseBlock = true;
        _serverOriginated = false;
        return;
    }

    if (line.startsWith("%")) {
        handleNotification(line);
    }
}

std::optional<TmuxNotification> TmuxGateway::parseNotification(const QByteArray &line)
{
    if (line.startsWith("%output ")) {
        int firstSpace = line.indexOf(' ', 8);
        if (firstSpace < 0) {
            return std::nullopt;
        }
        QByteArray paneToken = line.mid(8, firstSpace - 8);
        int paneId = parsePaneId(paneToken);
        if (paneId < 0) {
            return std::nullopt;
        }
        QByteArray encoded = line.mid(firstSpace + 1);
        return TmuxOutputNotification{paneId, decodeOctalEscapes(encoded)};

    } else if (line.startsWith("%extended-output ")) {
        // tmux sends this in place of %output once the client enables the
        // pause-after flag (see TmuxController::enableFlowControl). Format:
        // "%extended-output <pane-id> <age> [<reserved>...] : <value>" — age is
        // how many ms tmux had the output buffered, and any further fields up to
        // the " : " are reserved. The value is octal-escaped exactly like
        // %output. Without this branch, enabling flow control would make kmux
        // ignore all pane output.
        constexpr int prefixLen = 17; // strlen("%extended-output ")
        int firstSpace = line.indexOf(' ', prefixLen);
        if (firstSpace < 0) {
            return std::nullopt;
        }
        int paneId = parsePaneId(line.mid(prefixLen, firstSpace - prefixLen));
        if (paneId < 0) {
            return std::nullopt;
        }
        int sep = line.indexOf(" : ", firstSpace);
        if (sep < 0) {
            return std::nullopt;
        }
        return TmuxOutputNotification{paneId, decodeOctalEscapes(line.mid(sep + 3))};

    } else if (line.startsWith("%layout-change ")) {
        QList<QByteArray> parts = line.mid(15).split(' ');
        if (parts.size() < 2) {
            return std::nullopt;
        }
        int windowId = parseWindowId(parts[0]);
        if (windowId < 0) {
            return std::nullopt;
        }
        QString layout = QString::fromUtf8(parts[1]);
        QString visibleLayout;
        bool zoomed = false;
        if (parts.size() >= 3) {
            visibleLayout = QString::fromUtf8(parts[2]);
        }
        if (parts.size() >= 4) {
            zoomed = parts[3].contains('Z');
        }
        return TmuxLayoutChangedNotification{windowId, layout, visibleLayout, zoomed};

    } else if (line.startsWith("%window-add ")) {
        int windowId = parseWindowId(line.mid(12));
        if (windowId < 0) {
            return std::nullopt;
        }
        return TmuxWindowAddedNotification{windowId};

    } else if (line.startsWith("%window-close ") || line.startsWith("%unlinked-window-close ")) {
        QByteArray rest = line.startsWith("%window-close ") ? line.mid(14) : line.mid(23);
        int windowId = parseWindowId(rest.split(' ').first());
        if (windowId < 0) {
            return std::nullopt;
        }
        return TmuxWindowClosedNotification{windowId};

    } else if (line.startsWith("%window-renamed ")) {
        QByteArray rest = line.mid(16);
        int spaceIdx = rest.indexOf(' ');
        if (spaceIdx < 0) {
            return std::nullopt;
        }
        int windowId = parseWindowId(rest.left(spaceIdx));
        if (windowId < 0) {
            return std::nullopt;
        }
        QString name = QString::fromUtf8(rest.mid(spaceIdx + 1));
        return TmuxWindowRenamedNotification{windowId, name};

    } else if (line.startsWith("%window-pane-changed ")) {
        QList<QByteArray> parts = line.mid(21).split(' ');
        if (parts.size() < 2) {
            return std::nullopt;
        }
        int windowId = parseWindowId(parts[0]);
        int paneId = parsePaneId(parts[1]);
        if (windowId < 0 || paneId < 0) {
            return std::nullopt;
        }
        return TmuxWindowPaneChangedNotification{windowId, paneId};

    } else if (line.startsWith("%session-changed ")) {
        QByteArray rest = line.mid(17);
        int spaceIdx = rest.indexOf(' ');
        if (spaceIdx < 0) {
            return std::nullopt;
        }
        int sessionId = parseSessionId(rest.left(spaceIdx));
        if (sessionId < 0) {
            return std::nullopt;
        }
        QString name = QString::fromUtf8(rest.mid(spaceIdx + 1));
        return TmuxSessionChangedNotification{sessionId, name};

    } else if (line.startsWith("%session-renamed ")) {
        QString name = QString::fromUtf8(line.mid(17));
        return TmuxSessionRenamedNotification{name};

    } else if (line == "%sessions-changed" || line.startsWith("%sessions-changed ")) {
        return TmuxSessionsChangedNotification{};

    } else if (line.startsWith("%session-window-changed ")) {
        QList<QByteArray> parts = line.mid(24).split(' ');
        if (parts.size() < 2) {
            return std::nullopt;
        }
        int sessionId = parseSessionId(parts[0]);
        int windowId = parseWindowId(parts[1]);
        if (sessionId < 0 || windowId < 0) {
            return std::nullopt;
        }
        return TmuxSessionWindowChangedNotification{sessionId, windowId};

    } else if (line.startsWith("%subscription-changed ")) {
        // Format:
        // %subscription-changed <name> <session-id> <window-id>
        //     <window-index> <pane-id> ... : <value>
        // Keep the value intact: formats may contain spaces, and future tmux
        // versions may add fields before the delimiter.
        QByteArray rest = line.mid(22);
        int separator = rest.indexOf(" : ");
        if (separator < 0) {
            return std::nullopt;
        }
        const QList<QByteArray> parts = rest.left(separator).split(' ');
        if (parts.size() < 5) {
            return std::nullopt;
        }

        const int sessionId = parseSessionId(parts[1]);
        const int windowId = parts[2] == "-" ? -1 : parseWindowId(parts[2]);
        bool windowIndexOk = false;
        const int windowIndex = parts[3] == "-" ? -1 : parts[3].toInt(&windowIndexOk);
        const int paneId = parts[4] == "-" ? -1 : parsePaneId(parts[4]);
        if (sessionId < 0 || (parts[2] != "-" && windowId < 0) || (parts[3] != "-" && !windowIndexOk) || (parts[4] != "-" && paneId < 0)) {
            return std::nullopt;
        }

        return TmuxSubscriptionChangedNotification{QString::fromUtf8(parts[0]),
                                                   sessionId,
                                                   windowId,
                                                   windowIndex,
                                                   paneId,
                                                   QString::fromUtf8(rest.mid(separator + 3))};

    } else if (line.startsWith("%pause ")) {
        int paneId = parsePaneId(line.mid(7));
        if (paneId < 0) {
            return std::nullopt;
        }
        return TmuxPanePausedNotification{paneId};

    } else if (line.startsWith("%continue ")) {
        int paneId = parsePaneId(line.mid(10));
        if (paneId < 0) {
            return std::nullopt;
        }
        return TmuxPaneContinuedNotification{paneId};

    } else if (line.startsWith("%pane-mode-changed ")) {
        int paneId = parsePaneId(line.mid(19));
        if (paneId < 0) {
            return std::nullopt;
        }
        return TmuxPaneModeChangedNotification{paneId};

    } else if (line.startsWith("%client-session-changed ")) {
        // %client-session-changed clientname $sessionId session name...
        const QByteArray rest = line.mid(24);
        const int firstSpace = rest.indexOf(' ');
        if (firstSpace < 0) {
            return std::nullopt;
        }
        const int secondSpace = rest.indexOf(' ', firstSpace + 1);
        if (secondSpace < 0) {
            return std::nullopt;
        }
        const QString clientName = QString::fromUtf8(rest.left(firstSpace));
        const int sessionId = parseSessionId(rest.mid(firstSpace + 1, secondSpace - firstSpace - 1));
        if (sessionId < 0) {
            return std::nullopt;
        }
        const QString sessionName = QString::fromUtf8(rest.mid(secondSpace + 1));
        return TmuxClientSessionChangedNotification{clientName, sessionId, sessionName};

    } else if (line.startsWith("%client-detached ")) {
        QString clientName = QString::fromUtf8(line.mid(17));
        return TmuxClientDetachedNotification{clientName};

    } else if (line == "%exit" || line.startsWith("%exit ")) {
        QString reason;
        if (line.length() > 6) {
            reason = QString::fromUtf8(line.mid(6));
        }
        return TmuxExitNotification{reason};
    }

    return std::nullopt;
}

void TmuxGateway::handleNotification(const QByteArray &line)
{
    auto notification = parseNotification(line);
    if (!notification.has_value()) {
        return;
    }
    // Log everything except %output (too noisy)
    if (!line.startsWith("%output ")) {
        qCDebug(KonsoleTmuxGateway) << "notification:" << line;
    }

    std::visit(
        [this](auto &&n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, TmuxOutputNotification>) {
                Q_EMIT outputReceived(n.paneId, n.data);
            } else if constexpr (std::is_same_v<T, TmuxLayoutChangedNotification>) {
                Q_EMIT layoutChanged(n.windowId, n.layout, n.visibleLayout, n.zoomed);
            } else if constexpr (std::is_same_v<T, TmuxWindowAddedNotification>) {
                Q_EMIT windowAdded(n.windowId);
            } else if constexpr (std::is_same_v<T, TmuxWindowClosedNotification>) {
                Q_EMIT windowClosed(n.windowId);
            } else if constexpr (std::is_same_v<T, TmuxWindowRenamedNotification>) {
                Q_EMIT windowRenamed(n.windowId, n.name);
            } else if constexpr (std::is_same_v<T, TmuxWindowPaneChangedNotification>) {
                Q_EMIT windowPaneChanged(n.windowId, n.paneId);
            } else if constexpr (std::is_same_v<T, TmuxSessionChangedNotification>) {
                Q_EMIT sessionChanged(n.sessionId, n.name);
            } else if constexpr (std::is_same_v<T, TmuxSessionRenamedNotification>) {
                Q_EMIT sessionRenamed(n.name);
            } else if constexpr (std::is_same_v<T, TmuxSessionsChangedNotification>) {
                Q_EMIT sessionsChanged();
            } else if constexpr (std::is_same_v<T, TmuxSessionWindowChangedNotification>) {
                Q_EMIT sessionWindowChanged(n.sessionId, n.windowId);
            } else if constexpr (std::is_same_v<T, TmuxSubscriptionChangedNotification>) {
                Q_EMIT subscriptionChanged(n.name, n.sessionId, n.windowId, n.windowIndex, n.paneId, n.value);
            } else if constexpr (std::is_same_v<T, TmuxPanePausedNotification>) {
                Q_EMIT panePaused(n.paneId);
            } else if constexpr (std::is_same_v<T, TmuxPaneContinuedNotification>) {
                Q_EMIT paneContinued(n.paneId);
            } else if constexpr (std::is_same_v<T, TmuxPaneModeChangedNotification>) {
                Q_EMIT paneModeChanged(n.paneId);
            } else if constexpr (std::is_same_v<T, TmuxClientSessionChangedNotification>) {
                Q_EMIT clientSessionChanged(n.clientName, n.sessionId, n.sessionName);
            } else if constexpr (std::is_same_v<T, TmuxClientDetachedNotification>) {
                Q_EMIT clientDetached(n.clientName);
            } else if constexpr (std::is_same_v<T, TmuxExitNotification>) {
                _exited = true;
                _inResponseBlock = false;
                _serverOriginated = false;
                QList<CommandCallback> pendingCallbacks;
                if (_currentCommand.callback) {
                    pendingCallbacks.append(std::move(_currentCommand.callback));
                }
                _currentCommand = PendingCommand();
                while (!_pendingCommands.isEmpty()) {
                    PendingCommand pending = _pendingCommands.dequeue();
                    if (pending.callback) {
                        pendingCallbacks.append(std::move(pending.callback));
                    }
                }
                updateCommandTimeout();
                Q_EMIT exitReceived(n.reason);
                for (const auto &cb : pendingCallbacks) {
                    cb(false, QString());
                }
            }
        },
        notification.value());
}

void TmuxGateway::finishCurrentCommand(bool success)
{
    PendingCommand finished = std::move(_currentCommand);
    _currentCommand = PendingCommand();
    _inResponseBlock = false;
    _serverOriginated = false;
    updateCommandTimeout();
    qCDebug(KonsoleTmuxGateway) << "finishCommand:" << (success ? "OK" : "FAIL") << "cmd=" << finished.command << "response=" << finished.response.left(200);
    if (finished.callback) {
        finished.callback(success, finished.response);
    }
}

void TmuxGateway::setCommandTimeoutMs(int ms)
{
    _commandTimeoutMs = ms;
    // Apply a runtime change to an already-outstanding command immediately.
    // updateCommandTimeout() deliberately leaves active deadlines alone so
    // periodic sends cannot postpone them, so the setter must rearm explicitly.
    if (_commandTimeoutTimer != nullptr) {
        _commandTimeoutTimer->stop();
    }
    updateCommandTimeout();
}

void TmuxGateway::updateCommandTimeout()
{
    if (_commandTimeoutTimer == nullptr) {
        return;
    }
    if (_commandTimeoutMs > 0 && !_exited && hasOutstandingCommand()) {
        // Arm only if not already running. The deadline measures time since the
        // last *server reply*, NOT since our last *send* — so a command we send
        // while one is already outstanding must not push the deadline back.
        // (kmux re-sends a pane-title refresh every ~2s; with a 5s timeout,
        // restarting on each send would reset the deadline forever and a dead
        // link would never be detected — the "wifi off, no banner" bug.)
        if (!_commandTimeoutTimer->isActive()) {
            _commandTimeoutTimer->start(_commandTimeoutMs);
        }
    } else {
        _commandTimeoutTimer->stop();
    }
}

void TmuxGateway::noteServerActivity()
{
    if (_unresponsive) {
        _unresponsive = false;
        Q_EMIT responsive();
    }
    // Any byte from the server is proof of life: push the deadline out to a full
    // timeout from now (or stop it if nothing is outstanding). This is the only
    // place the deadline is reset — receiving data, not sending it.
    if (_commandTimeoutTimer != nullptr) {
        if (_commandTimeoutMs > 0 && !_exited && hasOutstandingCommand()) {
            _commandTimeoutTimer->start(_commandTimeoutMs);
        } else {
            _commandTimeoutTimer->stop();
        }
    }
}

void TmuxGateway::onCommandTimeout()
{
    if (_exited || !hasOutstandingCommand()) {
        return;
    }
    _unresponsive = true;
    qCWarning(KonsoleTmuxGateway) << "tmux control link unresponsive: no reply for" << _commandTimeoutMs << "ms,"
                                  << _pendingCommands.size() << "command(s) outstanding";
    Q_EMIT unresponsive();
}

void TmuxGateway::sendCommand(const TmuxCommand &command, CommandCallback callback)
{
    QString commandStr = command.build();

    if (_exited) {
        qCDebug(KonsoleTmuxGateway) << "sendCommand: DROPPED (exited):" << commandStr;
        if (callback) {
            callback(false, QString());
        }
        return;
    }

    qCDebug(KonsoleTmuxGateway) << "sendCommand:" << commandStr << "(queue depth:" << _pendingCommands.size() << ")";

    PendingCommand cmd;
    cmd.command = commandStr;
    cmd.callback = std::move(callback);
    _pendingCommands.enqueue(cmd);

    QByteArray data = commandStr.toUtf8() + '\n';
    writeToGateway(data);
    updateCommandTimeout();
}

void TmuxGateway::sendKeys(int paneId, const QByteArray &data)
{
    // Split into runs of literal-safe characters vs. hex-encoded characters.
    // Literal-safe: ASCII alphanumeric, selected special chars (following iTerm2),
    // and UTF-8 multi-byte sequences (e.g. Cyrillic, CJK, emoji).
    auto isAsciiLiteral = [](char c) -> bool {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == ')' || c == ':' || c == ','
            || c == '_';
    };

    auto isUtf8ContinuationByte = [](unsigned char c) -> bool {
        return (c & 0xC0) == 0x80;
    };

    // Return the byte length of a valid, complete RFC 3629 UTF-8 multi-byte
    // sequence starting at `pos`, or 0 if invalid or truncated. Checking this
    // up front avoids entering the literal branch on malformed lead bytes
    // (which previously looped forever without advancing `i`).
    auto validUtf8Length = [&](int pos) -> int {
        const unsigned char b0 = static_cast<unsigned char>(data[pos]);
        int seqLen = 0;
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            seqLen = 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            seqLen = 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            seqLen = 4;
        } else {
            return 0;
        }
        if (pos + seqLen > data.size()) {
            return 0;
        }
        const unsigned char b1 = static_cast<unsigned char>(data[pos + 1]);
        if (!isUtf8ContinuationByte(b1)) {
            return 0;
        }
        if (b0 == 0xE0 && b1 < 0xA0) {
            return 0; // overlong 3-byte
        }
        if (b0 == 0xED && b1 >= 0xA0) {
            return 0; // UTF-16 surrogate
        }
        if (b0 == 0xF0 && b1 < 0x90) {
            return 0; // overlong 4-byte
        }
        if (b0 == 0xF4 && b1 >= 0x90) {
            return 0; // > U+10FFFF
        }
        for (int j = 2; j < seqLen; ++j) {
            if (!isUtf8ContinuationByte(static_cast<unsigned char>(data[pos + j]))) {
                return 0;
            }
        }
        return seqLen;
    };

    // Well-known terminal escape sequences → tmux key names. In normal pane
    // input tmux converts the key name back to its byte sequence before
    // delivering it to the pane program. TmuxPaneManager never calls this
    // method while a pane mode is active: a mode binding can open an
    // interactive tmux prompt on the command-only control client and consume
    // subsequent protocol commands as prompt input.
    auto matchNamedKey = [&](int start) -> QPair<int, const char *> {
        const int remaining = data.size() - start;
        auto at = [&](int off) {
            return static_cast<unsigned char>(data[start + off]);
        };
        if (remaining >= 4 && at(0) == 0x1b && at(1) == '[') {
            if (at(2) == '3' && at(3) == '~') {
                return {4, "DC"};
            }
            if (at(2) == '5' && at(3) == '~') {
                return {4, "PPage"};
            }
            if (at(2) == '6' && at(3) == '~') {
                return {4, "NPage"};
            }
        }
        if (remaining >= 3 && at(0) == 0x1b && (at(1) == '[' || at(1) == 'O')) {
            switch (at(2)) {
            case 'A':
                return {3, "Up"};
            case 'B':
                return {3, "Down"};
            case 'C':
                return {3, "Right"};
            case 'D':
                return {3, "Left"};
            case 'H':
                return {3, "Home"};
            case 'F':
                return {3, "End"};
            }
        }
        if (remaining >= 1) {
            switch (at(0)) {
            case '\r':
                return {1, "Enter"};
            case '\t':
                return {1, "Tab"};
            case 0x7f:
                return {1, "BSpace"};
            }
        }
        return {0, nullptr};
    };

    int i = 0;
    while (i < data.size()) {
        auto [consumed, name] = matchNamedKey(i);
        if (name) {
            sendCommand(TmuxCommand(QStringLiteral("send-keys")).paneTarget(paneId).arg(QString::fromLatin1(name)));
            i += consumed;
            continue;
        }
        const int utf8Len = validUtf8Length(i);
        if (isAsciiLiteral(data[i]) || utf8Len > 0) {
            // Collect run of literal ASCII characters and valid UTF-8 sequences (max 1000 bytes)
            QByteArray literal;
            while (i < data.size() && literal.size() < 1000) {
                if (isAsciiLiteral(data[i])) {
                    literal.append(data[i]);
                    i++;
                } else {
                    const int seqLen = validUtf8Length(i);
                    if (seqLen <= 0) {
                        break;
                    }
                    literal.append(data.mid(i, seqLen));
                    i += seqLen;
                }
            }
            sendCommand(TmuxCommand(QStringLiteral("send-keys")).flag(QStringLiteral("-l")).paneTarget(paneId).arg(QString::fromUtf8(literal)));
        } else if (static_cast<unsigned char>(data[i]) >= 0x80) {
            // Raw high bytes (invalid/truncated UTF-8) must use `send-keys -H`
            // so tmux delivers exact bytes instead of re-encoding Unicode codepoints.
            QStringList rawHex;
            while (i < data.size() && static_cast<unsigned char>(data[i]) >= 0x80 && validUtf8Length(i) == 0 && rawHex.size() < 125) {
                const unsigned char b = static_cast<unsigned char>(data[i]);
                rawHex.append(QStringLiteral("%1").arg(b, 2, 16, QLatin1Char('0')));
                i++;
            }
            sendCommand(TmuxCommand(QStringLiteral("send-keys")).flag(QStringLiteral("-H")).paneTarget(paneId).arg(rawHex.join(QLatin1Char(' '))));
        } else {
            // Collect run of ASCII control/symbol hex-encoded characters (max 125)
            QStringList hexParts;
            while (i < data.size() && !isAsciiLiteral(data[i]) && static_cast<unsigned char>(data[i]) < 0x80 && matchNamedKey(i).second == nullptr
                   && hexParts.size() < 125) {
                unsigned char b = static_cast<unsigned char>(data[i]);
                if (b == 0) {
                    hexParts.append(QStringLiteral("C-Space"));
                } else {
                    hexParts.append(QStringLiteral("0x%1").arg(b, 0, 16));
                }
                i++;
            }
            sendCommand(TmuxCommand(QStringLiteral("send-keys"))
                             .paneTarget(paneId)
                             .arg(hexParts.join(QLatin1Char(' '))));
        }
    }
}

void TmuxGateway::detach()
{
    sendCommand(TmuxCommand(QStringLiteral("detach")));
}

QByteArray TmuxGateway::decodeOctalEscapes(const QByteArray &encoded)
{
    QByteArray result;
    result.reserve(encoded.size());

    int i = 0;
    while (i < encoded.size()) {
        char c = encoded[i];
        if (c == '\\' && i + 3 < encoded.size()) {
            // Try to read 3 octal digits
            int value = 0;
            bool valid = true;
            int j = i + 1;
            int digits = 0;
            while (digits < 3 && j < encoded.size()) {
                char d = encoded[j];
                if (d == '\r') {
                    // Skip carriage returns (tmux line driver artifact)
                    j++;
                    continue;
                }
                if (d < '0' || d > '7') {
                    valid = false;
                    break;
                }
                value = value * 8 + (d - '0');
                digits++;
                j++;
            }
            if (valid && digits == 3) {
                result.append(static_cast<char>(value));
                i = j;
            } else {
                result.append('?');
                i++;
            }
        } else if (static_cast<unsigned char>(c) < ' ' && c != '\t') {
            // Skip control characters (but not high bytes from UTF-8)
            i++;
        } else {
            result.append(c);
            i++;
        }
    }

    return result;
}

QByteArray TmuxGateway::decodeVisEncoded(const QByteArray &encoded)
{
    QByteArray result;
    result.reserve(encoded.size());

    int i = 0;
    while (i < encoded.size()) {
        char c = encoded[i];
        if (c == '\\' && i + 1 < encoded.size()) {
            char next = encoded[i + 1];
            // C-style escapes (VIS_CSTYLE)
            if (next == 'n') {
                result.append('\n');
                i += 2;
            } else if (next == 'r') {
                result.append('\r');
                i += 2;
            } else if (next == 't') {
                result.append('\t');
                i += 2;
            } else if (next == 'b') {
                result.append('\b');
                i += 2;
            } else if (next == 'a') {
                result.append('\a');
                i += 2;
            } else if (next == 'v') {
                result.append('\v');
                i += 2;
            } else if (next == 'f') {
                result.append('\f');
                i += 2;
            } else if (next == '0' && i + 3 < encoded.size() && encoded[i + 2] == '0' && encoded[i + 3] == '0') {
                result.append('\0');
                i += 4;
            } else if (next == '\\') {
                result.append('\\');
                i += 2;
            } else if (next >= '0' && next <= '7') {
                // Octal escape: \ddd (skip \r from line driver)
                int value = 0;
                int j = i + 1;
                int digits = 0;
                while (digits < 3 && j < encoded.size()) {
                    char d = encoded[j];
                    if (d == '\r') {
                        j++;
                        continue;
                    }
                    if (d < '0' || d > '7') {
                        break;
                    }
                    value = value * 8 + (d - '0');
                    digits++;
                    j++;
                }
                if (digits == 3) {
                    result.append(static_cast<char>(value));
                    i = j;
                } else {
                    result.append(c);
                    i++;
                }
            } else {
                result.append(c);
                i++;
            }
        } else {
            result.append(c);
            i++;
        }
    }

    return result;
}

int TmuxGateway::parsePaneId(const QByteArray &token)
{
    // Format: %<number>
    if (token.isEmpty() || token[0] != '%') {
        return -1;
    }
    bool ok = false;
    int id = token.mid(1).toInt(&ok);
    return ok ? id : -1;
}

int TmuxGateway::parseWindowId(const QByteArray &token)
{
    // Format: @<number>
    QByteArray trimmed = token.trimmed();
    if (trimmed.isEmpty() || trimmed[0] != '@') {
        return -1;
    }
    bool ok = false;
    int id = trimmed.mid(1).toInt(&ok);
    return ok ? id : -1;
}

int TmuxGateway::parseSessionId(const QByteArray &token)
{
    // Format: $<number>
    if (token.isEmpty() || token[0] != '$') {
        return -1;
    }
    bool ok = false;
    int id = token.mid(1).toInt(&ok);
    return ok ? id : -1;
}

void TmuxGateway::writeToGateway(const QByteArray &data)
{
    if (_writeCallback) {
        _writeCallback(data);
    }
}

} // namespace Konsole
