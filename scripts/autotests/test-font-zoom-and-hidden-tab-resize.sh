#!/usr/bin/env bash
# End-to-end tests for:
#   1. Font zoom (Ctrl+plus) syncing across split tmux panes AND shrinking tmux
#      pane dimensions instead of staying pinned by stale forced sizes.
#   2. Shrinking the kmux window also shrinks background (hidden) tmux tabs
#      instead of leaving them at the old larger dimensions.
# shellcheck disable=SC2329

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/autotests/lib.sh
source "$SCRIPT_DIR/lib.sh"

kmux_test_setup --wm --require tmux

SOCKET="$HOMEDIR/font-hidden-resize.sock"
SESSION="fontresize"
kmux_test_register_tmux_socket "$SOCKET"

# 2 windows: window 0 has 2 horizontal panes, window 1 is a hidden background tab.
tmux -S "$SOCKET" -f /dev/null new-session -d -s "$SESSION" -x 80 -y 24 'sleep 120'
P0=$(tmux -S "$SOCKET" display-message -p -t "$SESSION:0.0" '#{pane_id}')
P1=$(tmux -S "$SOCKET" split-window -h -P -F '#{pane_id}' -t "$P0" 'sleep 120')
W1=$(tmux -S "$SOCKET" new-window -d -P -F '#{window_id}' -t "$SESSION" 'sleep 120')
tmux -S "$SOCKET" select-window -t "$SESSION:0"

kmux_test_start "$LOGDIR/kmux.log" -S "$SOCKET" -s "$SESSION" --qwindowgeometry 1000x650
KMUX_PID=$KMUX_TEST_PID
if ! kmux_test_wait_visible_window "$KMUX_PID" "$LOGDIR/kmux.log" 20; then
    kmux_test_fail "kmux window did not appear"
fi
WIN_ID=$KMUX_TEST_WINDOW_ID

# Wait for initial negotiation to grow both windows above 80 cols.
initial_grown() {
    local w0 w1
    w0=$(tmux -S "$SOCKET" display-message -p -t "$SESSION:0" '#{window_width}' 2>/dev/null || echo 0)
    w1=$(tmux -S "$SOCKET" display-message -p -t "$W1" '#{window_width}' 2>/dev/null || echo 0)
    (( w0 > 100 && w1 > 100 ))
}
if ! kmux_test_wait_until 15 "both tabs to grow past 100 cols" initial_grown; then
    kmux_test_dump_tmux "$SOCKET" "$SESSION"
    kmux_test_fail "initial window size negotiation did not grow both tabs"
fi

read -r p0_before p1_before w0_before < <(tmux -S "$SOCKET" display-message -p -t "$P0" '#{pane_width}' && true; printf '')
p0_before=$(tmux -S "$SOCKET" display-message -p -t "$P0" '#{pane_width}')
p1_before=$(tmux -S "$SOCKET" display-message -p -t "$P1" '#{pane_width}')
w0_before=$(tmux -S "$SOCKET" display-message -p -t "$SESSION:0" '#{window_width}')
w1_before=$(tmux -S "$SOCKET" display-message -p -t "$W1" '#{window_width}')
echo "BEFORE font zoom: P0=$p0_before P1=$p1_before W0=$w0_before W1=$w1_before"

echo "=== 1. Increasing font size via Ctrl+plus in split tab 0 ==="
xdotool windowactivate --sync "$WIN_ID" 2>/dev/null || xdotool windowfocus --sync "$WIN_ID"
sleep 0.3
for _ in 1 2 3 4; do
    xdotool key --window "$WIN_ID" ctrl+plus
    sleep 0.15
done

both_panes_shrank() {
    local a b
    a=$(tmux -S "$SOCKET" display-message -p -t "$P0" '#{pane_width}' 2>/dev/null || echo 999)
    b=$(tmux -S "$SOCKET" display-message -p -t "$P1" '#{pane_width}' 2>/dev/null || echo 999)
    (( a < p0_before - 5 && b < p1_before - 5 ))
}
if ! kmux_test_wait_until 10 "both split panes to shrink after Ctrl+plus" both_panes_shrank; then
    kmux_test_dump_tmux "$SOCKET" "$SESSION"
    kmux_test_fail "Ctrl+plus did not sync font size and shrink both split panes (before: $p0_before,$p1_before)"
fi
p0_after=$(tmux -S "$SOCKET" display-message -p -t "$P0" '#{pane_width}')
p1_after=$(tmux -S "$SOCKET" display-message -p -t "$P1" '#{pane_width}')
echo "OK: Ctrl+plus shrank both split panes in sync (P0: $p0_before->$p0_after, P1: $p1_before->$p1_after)"

# Reset font size before testing window shrink on hidden tab.
xdotool key --window "$WIN_ID" ctrl+0
sleep 0.5
w0_pre_shrink=$(tmux -S "$SOCKET" display-message -p -t "$SESSION:0" '#{window_width}')
w1_pre_shrink=$(tmux -S "$SOCKET" display-message -p -t "$W1" '#{window_width}')
echo "BEFORE window shrink: W0=$w0_pre_shrink W1=$w1_pre_shrink"

echo "=== 2. Shrinking kmux window while staying on tab 0 ==="
xdotool windowsize --sync "$WIN_ID" 620 420

hidden_tab_shrank() {
    local w0 w1
    w0=$(tmux -S "$SOCKET" display-message -p -t "$SESSION:0" '#{window_width}' 2>/dev/null || echo 999)
    w1=$(tmux -S "$SOCKET" display-message -p -t "$W1" '#{window_width}' 2>/dev/null || echo 999)
    (( w0 < w0_pre_shrink - 15 && w1 < w1_pre_shrink - 15 ))
}
if ! kmux_test_wait_until 15 "both visible tab 0 and hidden tab 1 to shrink" hidden_tab_shrank; then
    kmux_test_dump_tmux "$SOCKET" "$SESSION"
    kmux_test_fail "shrinking kmux window did not shrink hidden tab 1 (W1 stayed at $(tmux -S "$SOCKET" display-message -p -t "$W1" '#{window_width}'))"
fi
w0_shrunk=$(tmux -S "$SOCKET" display-message -p -t "$SESSION:0" '#{window_width}')
w1_shrunk=$(tmux -S "$SOCKET" display-message -p -t "$W1" '#{window_width}')
echo "OK: window shrink shrank both visible tab 0 ($w0_pre_shrink->$w0_shrunk) and hidden tab 1 ($w1_pre_shrink->$w1_shrunk)"

kmux_test_pass "font zoom synced across split panes and window shrink resized hidden tabs end-to-end"
