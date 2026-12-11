#!/usr/bin/env bash
# End-to-end tests for:
#   1. Server-side `tmux detach-client` processes `%exit` cleanly instead of
#      dropping it in onProcessFinished and spuriously auto-reconnecting.
#   2. Killing the tmux server while Prefix Palette (Ctrl+b) is open does not
#      crash (no dangling TmuxController UAF).
#   3. Killing the tmux server while Tree Switcher (Ctrl+b w) is open does not
#      crash (no dangling TmuxController UAF).
#   4. Minimizing/unmapping MainWindow does not permanently persist Hidden=true
#      for visible toolbars in kmuxstaterc.
# shellcheck disable=SC2329

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/autotests/lib.sh
source "$SCRIPT_DIR/lib.sh"

kmux_test_setup --wm --require tmux

echo "=== 1. Server-side tmux detach-client must exit cleanly without reconnecting ==="
SOCK1="$HOMEDIR/detach.sock"
kmux_test_register_tmux_socket "$SOCK1"
tmux -S "$SOCK1" -f /dev/null new-session -d -s detach-e2e 'sleep 120'

kmux_test_start "$LOGDIR/kmux-detach.log" -S "$SOCK1" -s detach-e2e
PID1=$KMUX_TEST_PID
if ! kmux_test_wait_visible_window "$PID1" "$LOGDIR/kmux-detach.log" 20; then
    kmux_test_fail "kmux window 1 did not appear"
fi
WIN1=$KMUX_TEST_WINDOW_ID

# Also verify unmapping (minimizing) does NOT persist Hidden=true on mainToolBar.
xdotool windowunmap "$WIN1"
sleep 0.4
xdotool windowmap "$WIN1"
sleep 0.4
STATE_FILE="$XDG_STATE_HOME/kmuxstaterc"
if [[ -f "$STATE_FILE" ]] && awk '
    /^\[MainWindow\]\[Toolbar mainToolBar\]/ { in_tb=1; next }
    /^\[/ { in_tb=0 }
    in_tb && /^Hidden=true$/ { found=1 }
    END { exit !found }
' "$STATE_FILE"; then
    cat "$STATE_FILE" >&2
    kmux_test_fail "unmapping/minimizing MainWindow permanently wrote Hidden=true for mainToolBar"
fi
echo "OK: unmapping MainWindow did not persist Hidden=true on mainToolBar"

client_name=$(tmux -S "$SOCK1" list-clients -F '#{client_name}' 2>/dev/null | head -1)
[[ -n "$client_name" ]] || kmux_test_fail "could not find attached tmux client"

tmux -S "$SOCK1" detach-client -t "$client_name"
if ! kmux_test_wait_process_exit "$PID1" 15; then
    kmux_test_dump_tmux "$SOCK1" detach-e2e
    kmux_test_dump_log "$LOGDIR/kmux-detach.log" 80
    kmux_test_fail "kmux did not exit after server-side detach-client (likely dropped %exit and reconnected)"
fi
[[ "$KMUX_TEST_EXIT_STATUS" -eq 0 ]] || kmux_test_fail "kmux exited with status $KMUX_TEST_EXIT_STATUS after detach-client"
remaining_clients=$(tmux -S "$SOCK1" list-clients 2>/dev/null | wc -l)
[[ "$remaining_clients" -eq 0 ]] || kmux_test_fail "kmux spuriously reconnected after detach-client ($remaining_clients clients)"
echo "OK: server-side detach-client exited cleanly with 0 remaining clients"

echo "=== 2. Killing tmux server while Prefix Palette is open must not crash ==="
SOCK2="$HOMEDIR/palette-uaf.sock"
kmux_test_register_tmux_socket "$SOCK2"
tmux -S "$SOCK2" -f /dev/null new-session -d -s palette-e2e 'sleep 120'

kmux_test_start "$LOGDIR/kmux-palette.log" -S "$SOCK2" -s palette-e2e
PID2=$KMUX_TEST_PID
if ! kmux_test_wait_visible_window "$PID2" "$LOGDIR/kmux-palette.log" 20; then
    kmux_test_fail "kmux window 2 did not appear"
fi
WIN2=$KMUX_TEST_WINDOW_ID
xdotool windowactivate --sync "$WIN2" 2>/dev/null || xdotool windowfocus --sync "$WIN2"
sleep 0.5
xdotool key --window "$WIN2" ctrl+b
sleep 0.3
tmux -S "$SOCK2" kill-server
# Press a key while/right after server dies to exercise any dangling controller path.
xdotool key --window "$WIN2" n 2>/dev/null || true
if ! kmux_test_wait_process_exit "$PID2" 15; then
    kmux_test_dump_log "$LOGDIR/kmux-palette.log" 80
    kmux_test_fail "kmux did not exit after kill-server with prefix palette open"
fi
[[ "$KMUX_TEST_EXIT_STATUS" -eq 0 ]] || kmux_test_fail "kmux crashed (exit $KMUX_TEST_EXIT_STATUS) when server died with prefix palette open"
echo "OK: killing server with Prefix Palette open exited cleanly (status 0)"

echo "=== 3. Killing tmux server while Tree Switcher is open must not crash ==="
SOCK3="$HOMEDIR/tree-uaf.sock"
kmux_test_register_tmux_socket "$SOCK3"
tmux -S "$SOCK3" -f /dev/null new-session -d -s tree-e2e 'sleep 120'

kmux_test_start "$LOGDIR/kmux-tree.log" -S "$SOCK3" -s tree-e2e
PID3=$KMUX_TEST_PID
if ! kmux_test_wait_visible_window "$PID3" "$LOGDIR/kmux-tree.log" 20; then
    kmux_test_fail "kmux window 3 did not appear"
fi
WIN3=$KMUX_TEST_WINDOW_ID
xdotool windowactivate --sync "$WIN3" 2>/dev/null || xdotool windowfocus --sync "$WIN3"
sleep 0.5
xdotool key --window "$WIN3" ctrl+b
sleep 0.25
xdotool key --window "$WIN3" w
sleep 0.4
tmux -S "$SOCK3" kill-server
xdotool key --window "$WIN3" Return 2>/dev/null || true
if ! kmux_test_wait_process_exit "$PID3" 15; then
    kmux_test_dump_log "$LOGDIR/kmux-tree.log" 80
    kmux_test_fail "kmux did not exit after kill-server with tree switcher open"
fi
[[ "$KMUX_TEST_EXIT_STATUS" -eq 0 ]] || kmux_test_fail "kmux crashed (exit $KMUX_TEST_EXIT_STATUS) when server died with tree switcher open"
echo "OK: killing server with Tree Switcher open exited cleanly (status 0)"

kmux_test_pass "server detach, toolbar minimize safety, and popup disconnect UAF guards all passed end-to-end"
