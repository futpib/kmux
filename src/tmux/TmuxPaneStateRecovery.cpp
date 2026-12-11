/*
    SPDX-FileCopyrightText: 2025 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "TmuxPaneStateRecovery.h"

#include "TmuxCommand.h"
#include "TmuxGateway.h"
#include "TmuxPaneManager.h"
#include "TmuxPaneOptions.h"

#include "Emulation.h"
#include "Vt102Emulation.h"
#include "session/VirtualSession.h"

namespace Konsole
{

TmuxPaneStateRecovery::TmuxPaneStateRecovery(TmuxGateway *gateway, TmuxPaneManager *paneManager, QObject *parent)
    : QObject(parent)
    , _gateway(gateway)
    , _paneManager(paneManager)
{
}

void TmuxPaneStateRecovery::setGateway(TmuxGateway *gateway)
{
    _gateway = gateway;
}

namespace
{
TmuxFormatSpec paneStateSpec()
{
    return TmuxFormatSpec({
        QStringLiteral("pane_id"),
        QStringLiteral("alternate_on"),
        QStringLiteral("cursor_x"),
        QStringLiteral("cursor_y"),
        QStringLiteral("scroll_region_upper"),
        QStringLiteral("scroll_region_lower"),
        QStringLiteral("cursor_flag"),
        QStringLiteral("insert_flag"),
        QStringLiteral("keypad_cursor_flag"),
        QStringLiteral("keypad_flag"),
        QStringLiteral("wrap_flag"),
        QStringLiteral("mouse_standard_flag"),
        QStringLiteral("mouse_button_flag"),
        QStringLiteral("mouse_any_flag"),
        QStringLiteral("mouse_sgr_flag"),
        QLatin1String(TmuxKittyKeyboardStateOption),
    });
}
} // namespace

void TmuxPaneStateRecovery::queryPaneStates(int windowId)
{
    if (!_gateway) {
        return;
    }
    TmuxFormatSpec spec = paneStateSpec();
    _gateway->sendCommand(TmuxCommand(QStringLiteral("list-panes")).windowTarget(windowId).format(spec),
                          [this, windowId, spec](bool success, const QString &response) {
                              handlePaneStateResponse(windowId, success, response, spec);
                          });
}

void TmuxPaneStateRecovery::handlePaneStateResponse(int windowId, bool success, const QString &response, const TmuxFormatSpec &spec)
{
    Q_UNUSED(windowId)

    if (!success || response.isEmpty()) {
        return;
    }

    for (const auto &row : spec.parseRows(response)) {
        const QString paneIdStr = row.value(QStringLiteral("pane_id"));
        if (!paneIdStr.startsWith(QLatin1Char('%'))) {
            continue;
        }
        int paneId = paneIdStr.mid(1).toInt();

        TmuxPaneState state;
        state.paneId = paneId;
        state.alternateOn = row.value(QStringLiteral("alternate_on")) == QLatin1String("1");
        state.cursorX = row.value(QStringLiteral("cursor_x")).toInt();
        state.cursorY = row.value(QStringLiteral("cursor_y")).toInt();
        state.scrollRegionUpper = row.value(QStringLiteral("scroll_region_upper")).toInt();
        state.scrollRegionLower = row.value(QStringLiteral("scroll_region_lower")).toInt();
        state.cursorVisible = row.value(QStringLiteral("cursor_flag")) == QLatin1String("1");
        state.insertMode = row.value(QStringLiteral("insert_flag")) == QLatin1String("1");
        state.appCursorKeys = row.value(QStringLiteral("keypad_cursor_flag")) == QLatin1String("1");
        state.appKeypad = row.value(QStringLiteral("keypad_flag")) == QLatin1String("1");
        state.wrapMode = row.value(QStringLiteral("wrap_flag")) == QLatin1String("1");
        state.mouseStandard = row.value(QStringLiteral("mouse_standard_flag")) == QLatin1String("1");
        state.mouseButton = row.value(QStringLiteral("mouse_button_flag")) == QLatin1String("1");
        state.mouseAny = row.value(QStringLiteral("mouse_any_flag")) == QLatin1String("1");
        state.mouseSGR = row.value(QStringLiteral("mouse_sgr_flag")) == QLatin1String("1");
        state.kittyKeyboardState = row.value(QLatin1String(TmuxKittyKeyboardStateOption));

        _paneStates[paneId] = state;
    }
}

void TmuxPaneStateRecovery::setPaneDimensions(int paneId, int width, int height)
{
    _paneDimensions[paneId] = qMakePair(width, height);
}

void TmuxPaneStateRecovery::capturePaneHistory(int paneId)
{
    if (!_gateway) {
        Q_EMIT paneRecoveryComplete(paneId);
        return;
    }
    _pendingCapture.insert(paneId);
    const auto *session = _paneManager->sessionForPane(paneId);
    const int historyLimit = session ? session->historySize() : -1;
    // tmux counts -S in physical history rows. Fetch only the history this
    // session can retain; zero still captures the entire visible screen.
    const QString start = historyLimit < 0 ? QStringLiteral("-") : QString::number(-historyLimit);
    _gateway->sendCommand(TmuxCommand(QStringLiteral("capture-pane"))
                              .flag(QStringLiteral("-p"))
                              .flag(QStringLiteral("-J"))
                              .flag(QStringLiteral("-e"))
                              .paneTarget(paneId)
                              .flag(QStringLiteral("-S"))
                              .arg(start),
                          [this, paneId](bool success, const QString &response) {
                              handleCapturePaneResponse(paneId, success, response);
                          });
}

bool TmuxPaneStateRecovery::isPendingCapture(int paneId) const
{
    return _pendingCapture.contains(paneId);
}

void TmuxPaneStateRecovery::handleCapturePaneResponse(int paneId, bool success, const QString &response)
{
    _pendingCapture.remove(paneId);

    if (!success) {
        Q_EMIT paneRecoveryComplete(paneId);
        return;
    }

    auto *session = qobject_cast<VirtualSession *>(_paneManager->sessionForPane(paneId));
    if (!session) {
        Q_EMIT paneRecoveryComplete(paneId);
        return;
    }

    // Set the emulation screen size to match the tmux pane dimensions
    // before injecting content, so long lines wrap at the correct column
    if (_paneDimensions.contains(paneId)) {
        auto dims = _paneDimensions.take(paneId);
        session->emulation()->setImageSize(dims.second, dims.first);
    }

    // If the pane is on the alternate screen (a full-screen TUI like htop/vim),
    // capture-pane returns the *alternate* screen's contents — so we must switch
    // to the alternate screen BEFORE injecting the captured frame. Conversely,
    // if the pane left the alternate screen while disconnected or suppressed,
    // explicitly return to the primary screen before replaying history.
    const bool hasState = _paneStates.contains(paneId);
    const bool alternateOn = hasState && _paneStates[paneId].alternateOn;
    if (alternateOn) {
        static const char altScreenSeq[] = "\033[?1049h";
        session->injectData(altScreenSeq, sizeof(altScreenSeq) - 1);
    } else if (hasState) {
        static const char mainScreenSeq[] = "\033[?1049l";
        session->injectData(mainScreenSeq, sizeof(mainScreenSeq) - 1);
    }

    // Reset SGR attributes, DECSTBM scroll margins, insert/origin/wrap modes,
    // and clear existing scrollback + visible screen before replaying captured
    // history so prior scrollback is not duplicated and active margins/modes
    // cannot mangle the capture.
    static const char clearSeq[] = "\033[0m\033[r\033[4l\033[?6l\033[?7h\033[3J\033[2J\033[H";
    session->injectData(clearSeq, sizeof(clearSeq) - 1);

    // Do NOT trim trailing blank lines. `capture-pane -p -S -` returns the full
    // scrollback plus the visible screen (history + pane_height rows); the blank
    // rows below the cursor are part of the visible screen, not spurious padding.
    // Injecting every row makes the last pane_height rows the visible screen —
    // matching tmux exactly — so the absolute cursor position restored by
    // applyPaneState() lands on the right row. Trimming those blanks shifted the
    // content up relative to the cursor on an over-tall capture: the prompt/input
    // line was pushed to the bottom while the cursor stayed on its original row,
    // so typed input rendered on the wrong row (e.g. on a TUI's box border).

    // Replay in batches rather than allocating every QString row and
    // restarting the emulator's output timers for each one.
    QByteArray data;
    data.reserve(64 * 1024);
    bool first = true;
    for (const QStringView line : QStringView(response).tokenize(QLatin1Char('\n'))) {
        if (!first) {
            data.append("\r\n");
        }
        first = false;
        data.append(line.toUtf8());
        if (data.size() >= 64 * 1024) {
            session->injectData(data.constData(), data.size());
            data.clear();
        }
    }
    if (!data.isEmpty()) {
        session->injectData(data.constData(), data.size());
    }

    applyPaneState(paneId);
    // Recovery replays at the captured grid size. The view may have resized
    // while that capture was in flight, without another size-change signal
    // pending to bring the emulation back to its current dimensions.
    const auto views = session->views();
    if (!views.isEmpty() && views.first()->isVisible()) {
        session->emulation()->setImageSize(views.first()->lines(), views.first()->columns());
    }
    Q_EMIT paneRecoveryComplete(paneId);
}

void TmuxPaneStateRecovery::applyPaneState(int paneId)
{
    if (!_paneStates.contains(paneId)) {
        return;
    }

    auto *session = qobject_cast<VirtualSession *>(_paneManager->sessionForPane(paneId));
    if (!session) {
        return;
    }

    const TmuxPaneState &state = _paneStates[paneId];
    QByteArray seq;

    if (auto *vtEmulation = qobject_cast<Vt102Emulation *>(session->emulation())) {
        vtEmulation->restoreKittyKeyboardState(state.kittyKeyboardState);
    }

    // Note: entering/leaving the alternate screen (\033[?1049h / \033[?1049l)
    // is handled in handleCapturePaneResponse *before* injecting the captured
    // frame, because \033[?1049h clears the screen. By the time this runs we're
    // already on the correct screen; explicitly reconcile both enabled and
    // disabled modes so recovering an existing VirtualSession clears stale
    // modes from a TUI that exited while disconnected/suppressed.

    if (state.scrollRegionUpper != 0 || state.scrollRegionLower != -1) {
        int lower = state.scrollRegionLower;
        if (lower < 0) {
            lower = 9999;
        }
        seq.append(QStringLiteral("\033[%1;%2r").arg(state.scrollRegionUpper + 1).arg(lower + 1).toUtf8());
    } else {
        seq.append("\033[r");
    }

    seq.append(QStringLiteral("\033[%1;%2H").arg(state.cursorY + 1).arg(state.cursorX + 1).toUtf8());

    seq.append(state.cursorVisible ? "\033[?25h" : "\033[?25l");
    seq.append(state.insertMode ? "\033[4h" : "\033[4l");
    seq.append(state.appCursorKeys ? "\033[?1h" : "\033[?1l");
    seq.append(state.appKeypad ? "\033=" : "\033>");
    seq.append(state.wrapMode ? "\033[?7h" : "\033[?7l");

    seq.append(state.mouseStandard ? "\033[?1000h" : "\033[?1000l");
    seq.append(state.mouseButton ? "\033[?1002h" : "\033[?1002l");
    seq.append(state.mouseAny ? "\033[?1003h" : "\033[?1003l");
    seq.append(state.mouseSGR ? "\033[?1006h" : "\033[?1006l");

    if (!seq.isEmpty()) {
        session->injectData(seq.constData(), seq.size());
    }

    _paneStates.remove(paneId);
}

void TmuxPaneStateRecovery::clear()
{
    _paneStates.clear();
    _paneDimensions.clear();
    _pendingCapture.clear();
}

} // namespace Konsole

#include "moc_TmuxPaneStateRecovery.cpp"
