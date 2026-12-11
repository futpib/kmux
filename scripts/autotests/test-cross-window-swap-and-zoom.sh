#!/usr/bin/env bash
# End-to-end tests for:
#   1. Attaching to an already-zoomed multi-pane tmux window restores full-width
#      zoom instead of rendering panes half-width.
#   2. Switching zoomed pane (`select-pane -Z`) and killing a background pane
#      while zoomed keep the window live and responsive.
#   3. Cross-window `swap-pane` (both multi-pane and single-pane windows) keeps
#      both windows and all swapped panes alive without destroying live sessions.
# shellcheck disable=SC2329

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/autotests/lib.sh
source "$SCRIPT_DIR/lib.sh"

kmux_test_setup --x11 --require tmux

SOCKET="$HOMEDIR/swap-zoom.sock"
SESSION="swapzoom"
kmux_test_register_tmux_socket "$SOCKET"

# Window 0: 2 panes, zoomed on pane 0 BEFORE kmux attaches.
tmux -S "$SOCKET" -f /dev/null new-session -d -s "$SESSION" -x 120 -y 36 'bash --norc --noprofile'
P0=$(tmux -S "$SOCKET" display-message -p -t "$SESSION:0.0" '#{pane_id}')
P1=$(tmux -S "$SOCKET" split-window -h -P -F '#{pane_id}' -t "$P0" 'bash --norc --noprofile')
tmux -S "$SOCKET" select-pane -t "$P0"
tmux -S "$SOCKET" resize-pane -Z -t "$P0"

# Window 1: 2 panes (unzoomed).
W1_INFO=$(tmux -S "$SOCKET" new-window -d -P -F '#{window_id} #{pane_id}' -t "$SESSION" 'bash --norc --noprofile')
P2=${W1_INFO#* }
P3=$(tmux -S "$SOCKET" split-window -h -P -F '#{pane_id}' -t "$P2" 'bash --norc --noprofile')

# Window 2 & Window 3: single-pane windows for single-pane cross-window swap.
W2_INFO=$(tmux -S "$SOCKET" new-window -d -P -F '#{window_id} #{pane_id}' -t "$SESSION" 'bash --norc --noprofile')
P4=${W2_INFO#* }
W3_INFO=$(tmux -S "$SOCKET" new-window -d -P -F '#{window_id} #{pane_id}' -t "$SESSION" 'bash --norc --noprofile')
P5=${W3_INFO#* }

echo "=== Launching kmux attached to already-zoomed session ==="
kmux_test_start "$LOGDIR/kmux.log" -S "$SOCKET" -s "$SESSION" --qwindowgeometry 1000x650
KMUX_PID=$KMUX_TEST_PID
if ! kmux_test_wait_visible_window "$KMUX_PID" "$LOGDIR/kmux.log" 20; then
    kmux_test_fail "kmux window did not appear"
fi
if ! kmux_test_wait_dbus_service "$KMUX_PID" 10; then
    kmux_test_fail "kmux D-Bus service did not register"
fi
DBUS_SVC=$KMUX_TEST_DBUS_SERVICE

all_six_sessions_ready() {
    local count
    count=$(kmux_test_dbus_children "$DBUS_SVC" /Sessions | wc -l)
    [[ "$count" -eq 6 ]]
}
if ! kmux_test_wait_until 15 "6 kmux sessions (panes)" all_six_sessions_ready; then
    kmux_test_dump_tmux "$SOCKET" "$SESSION"
    kmux_test_fail "expected 6 pane sessions on attach"
fi

# Verify zoomed pane P0 kept full window width in tmux (not half-width).
p0_dims=$(tmux -S "$SOCKET" display-message -p -t "$P0" '#{pane_width} #{window_width} #{window_zoomed_flag}')
read -r p0_w win0_w zflag <<<"$p0_dims"
if [[ "$zflag" != "1" || "$p0_w" -ne "$win0_w" ]]; then
    kmux_test_dump_tmux "$SOCKET" "$SESSION"
    kmux_test_fail "attached zoomed pane expected full width ($win0_w), got pane_width=$p0_w zoomed=$zflag"
fi
echo "OK: attached already-zoomed window kept zoomed pane at full width ($p0_w cols)"

echo "=== Switching zoomed pane (select-pane -Z) ==="
tmux -S "$SOCKET" select-pane -Z -t "$P1"
sleep 0.4
kill -0 "$KMUX_PID" || kmux_test_fail "kmux crashed during select-pane -Z"

echo "=== Unzooming and performing multi-pane cross-window swap-pane ==="
tmux -S "$SOCKET" resize-pane -Z -t "$P1"
sleep 0.3
tmux -S "$SOCKET" swap-pane -s "$P0" -t "$P2"
sleep 0.6

if ! kill -0 "$KMUX_PID"; then
    kmux_test_dump_log "$LOGDIR/kmux.log" 80
    kmux_test_fail "kmux crashed during multi-pane cross-window swap-pane"
fi
sessions_after_swap=$(kmux_test_dbus_children "$DBUS_SVC" /Sessions | wc -l)
if [[ "$sessions_after_swap" -ne 6 ]]; then
    kmux_test_dump_tmux "$SOCKET" "$SESSION"
    kmux_test_fail "multi-pane cross-window swap destroyed pane sessions (expected 6, got $sessions_after_swap)"
fi
echo "OK: multi-pane cross-window swap-pane preserved all 6 pane sessions"

echo "=== Performing single-pane cross-window swap-pane ==="
tmux -S "$SOCKET" swap-pane -s "$P4" -t "$P5"
sleep 0.6

if ! kill -0 "$KMUX_PID"; then
    kmux_test_dump_log "$LOGDIR/kmux.log" 80
    kmux_test_fail "kmux crashed during single-pane cross-window swap-pane"
fi
sessions_after_single_swap=$(kmux_test_dbus_children "$DBUS_SVC" /Sessions | wc -l)
if [[ "$sessions_after_single_swap" -ne 6 ]]; then
    kmux_test_dump_tmux "$SOCKET" "$SESSION"
    kmux_test_fail "single-pane cross-window swap destroyed pane sessions (expected 6, got $sessions_after_single_swap)"
fi
echo "OK: single-pane cross-window swap-pane preserved all 6 pane sessions"

echo "=== Verifying background pane kill while zoomed ==="
tmux -S "$SOCKET" select-pane -t "$P2"
tmux -S "$SOCKET" resize-pane -Z -t "$P2"
sleep 0.3
tmux -S "$SOCKET" kill-pane -t "$P1"

five_sessions_ready() {
    local count
    count=$(kmux_test_dbus_children "$DBUS_SVC" /Sessions | wc -l)
    [[ "$count" -eq 5 ]]
}
if ! kmux_test_wait_until 10 "5 kmux sessions after killing background pane while zoomed" five_sessions_ready; then
    kmux_test_dump_tmux "$SOCKET" "$SESSION"
    kmux_test_fail "killing background pane while zoomed leaked its kmux session"
fi
echo "OK: killing background pane while zoomed cleaned up its session cleanly"

kmux_test_pass "initial zoom attach, cross-window multi/single-pane swaps, and zoomed background pane kill all work end-to-end"
