#!/usr/bin/env bash
# End-to-end test verifying that switching sessions inside a detached/new
# restricted kmux window does NOT close the window (regression test for
# `_restrictedWindowId` surviving `onSessionChanged()`), and that detaching
# after a session switch attaches the new window to the CURRENT session rather
# than the stale startup session.
# shellcheck disable=SC2329

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/autotests/lib.sh
source "$SCRIPT_DIR/lib.sh"

kmux_test_setup --wm --require tmux

SOCKET="$HOMEDIR/multiwin-switch.sock"
kmux_test_register_tmux_socket "$SOCKET"

tmux -S "$SOCKET" -f /dev/null new-session -d -s sessA 'sleep 120'
tmux -S "$SOCKET" new-window -d -t sessA 'sleep 120'
tmux -S "$SOCKET" new-session -d -s sessB 'sleep 120'
tmux -S "$SOCKET" new-window -d -t sessB 'sleep 120'

echo "=== Launching kmux on sessA ==="
kmux_test_start "$LOGDIR/kmux.log" -S "$SOCKET" -s sessA --qwindowgeometry 800x500
KMUX_PID=$KMUX_TEST_PID
if ! kmux_test_wait_visible_window "$KMUX_PID" "$LOGDIR/kmux.log" 20; then
    kmux_test_fail "initial kmux window did not appear"
fi
WIN1=$KMUX_TEST_WINDOW_ID

# Open a second kmux window via Ctrl+Shift+N (creates a restricted window on sessA).
echo "=== Opening restricted second kmux window via Ctrl+Shift+N ==="
xdotool windowactivate --sync "$WIN1" 2>/dev/null || xdotool windowfocus --sync "$WIN1"
sleep 0.5
xdotool key --window "$WIN1" ctrl+shift+n

two_clients_ready() {
    local count
    count=$(tmux -S "$SOCKET" list-clients 2>/dev/null | wc -l)
    [[ "$count" -eq 2 ]]
}
if ! kmux_test_wait_until 15 "second restricted kmux control client" two_clients_ready; then
    kmux_test_dump_tmux "$SOCKET" sessA
    kmux_test_dump_log "$LOGDIR/kmux.log" 80
    kmux_test_fail "Ctrl+Shift+N did not open a second control client"
fi

if ! kmux_test_wait_visible_window "$KMUX_PID" "$LOGDIR/kmux.log" 15 "$WIN1"; then
    kmux_test_fail "second kmux window did not become visible"
fi
WIN2=$KMUX_TEST_WINDOW_ID
echo "OK: two kmux windows visible (WIN1=$WIN1, WIN2=$WIN2)"

# Identify the second (restricted) client and switch it to sessB.
CLIENT2=$(tmux -S "$SOCKET" list-clients -F '#{client_created} #{client_name}' | sort -n | tail -1 | awk '{print $2}')
[[ -n "$CLIENT2" ]] || kmux_test_fail "could not identify second tmux client"

echo "=== Switching restricted window client ($CLIENT2) from sessA to sessB ==="
tmux -S "$SOCKET" switch-client -c "$CLIENT2" -t sessB

client2_on_sessB() {
    local sess
    sess=$(tmux -S "$SOCKET" list-clients -F '#{client_name} #{session_name}' 2>/dev/null | awk -v c="$CLIENT2" '$1 == c {print $2}')
    [[ "$sess" == "sessB" ]]
}
if ! kmux_test_wait_until 10 "client2 attached to sessB" client2_on_sessB; then
    kmux_test_dump_tmux "$SOCKET" sessB
    kmux_test_fail "client2 did not switch to sessB"
fi

# Give kmux plenty of time to process %session-changed and list-windows.
sleep 1.5

# Previously, `_restrictedWindowId` remained pinned to sessA's window ID,
# filtering out all windows of sessB and immediately closing WIN2!
visible_windows=$(xdotool search --onlyvisible --class kmux 2>/dev/null | wc -l)
if [[ "$visible_windows" -lt 2 ]]; then
    kmux_test_dump_tmux "$SOCKET" sessB
    kmux_test_dump_log "$LOGDIR/kmux.log" 80
    kmux_test_fail "restricted kmux window closed after switching to sessB (visible windows: $visible_windows)"
fi
clients_now=$(tmux -S "$SOCKET" list-clients 2>/dev/null | wc -l)
if [[ "$clients_now" -lt 2 ]]; then
    kmux_test_dump_tmux "$SOCKET" sessB
    kmux_test_fail "client2 disconnected after switching to sessB (clients: $clients_now)"
fi
echo "OK: restricted window stayed open after switching to sessB"

# Now press Ctrl+Shift+N inside WIN2 (which is now on sessB!) and verify the
# newly spawned third window attaches to sessB, NOT the stale startup sessA!
echo "=== Opening third kmux window from WIN2 (now on sessB) ==="
xdotool windowactivate --sync "$WIN2" 2>/dev/null || xdotool windowfocus --sync "$WIN2"
sleep 0.4
xdotool key --window "$WIN2" ctrl+shift+n

three_clients_ready() {
    local count
    count=$(tmux -S "$SOCKET" list-clients 2>/dev/null | wc -l)
    [[ "$count" -eq 3 ]]
}
if ! kmux_test_wait_until 15 "third kmux control client" three_clients_ready; then
    kmux_test_dump_tmux "$SOCKET" sessB
    kmux_test_dump_log "$LOGDIR/kmux.log" 80
    kmux_test_fail "Ctrl+Shift+N from WIN2 did not open a third control client"
fi

CLIENT3_SESSION=$(tmux -S "$SOCKET" list-clients -F '#{client_created} #{session_name}' | sort -n | tail -1 | awk '{print $2}')
if [[ "$CLIENT3_SESSION" != "sessB" ]]; then
    tmux -S "$SOCKET" list-clients -F '#{client_name} #{session_name}' >&2
    kmux_test_fail "new window spawned from sessB attached to wrong session '$CLIENT3_SESSION' (expected sessB)"
fi
echo "OK: new window spawned from WIN2 attached to current session sessB"

kmux_test_pass "restricted window survives session switch and spawns new windows on the current session end-to-end"
