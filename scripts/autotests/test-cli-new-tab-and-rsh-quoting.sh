#!/usr/bin/env bash
# End-to-end tests for:
#   1. `kmux --workdir` setting the initial tmux pane working directory.
#   2. `kmux --new-tab --workdir` opening a new tmux tab in the existing window
#      without spawning a second TmuxProcessBridge / duplicate tmux client.
#   3. `kmux --rsh "ssh ..."` quoting remote tmux arguments so spaces and shell
#      metacharacters in session names cannot split or execute commands on the
#      remote login shell.
# shellcheck disable=SC2329

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=scripts/autotests/lib.sh
source "$SCRIPT_DIR/lib.sh"

kmux_test_setup --x11 --require tmux

# Enable single-instance mode so `kmux --new-tab` reuses the existing window.
cat >"$XDG_CONFIG_HOME/kmuxrc" <<'EOF'
[KonsoleWindow]
UseSingleInstance=true
EOF

SOCKET="$HOMEDIR/local-cli.sock"
DIR_A="$HOMEDIR/dir alpha"
DIR_B="$HOMEDIR/dir beta"
mkdir -p "$DIR_A" "$DIR_B"
kmux_test_register_tmux_socket "$SOCKET"

echo "=== 1. Launching kmux with --workdir ==="
kmux_test_start "$LOGDIR/kmux-cli.log" --force-reuse -S "$SOCKET" -s cli-e2e --workdir "$DIR_A"
KMUX_PID=$KMUX_TEST_PID
if ! kmux_test_wait_visible_window "$KMUX_PID" "$LOGDIR/kmux-cli.log" 20; then
    kmux_test_fail "initial kmux window did not appear"
fi

initial_dir_ready() {
    local cwd
    cwd=$(tmux -S "$SOCKET" display-message -p -t cli-e2e '#{pane_current_path}' 2>/dev/null || true)
    [[ "$cwd" == "$DIR_A" ]]
}
if ! kmux_test_wait_until 15 "pane_current_path == $DIR_A" initial_dir_ready; then
    kmux_test_dump_tmux "$SOCKET" cli-e2e
    kmux_test_fail "kmux --workdir did not set initial pane directory"
fi
echo "OK: --workdir set initial pane directory to '$DIR_A'"

clients_before=$(tmux -S "$SOCKET" list-clients 2>/dev/null | wc -l)
[[ "$clients_before" -eq 1 ]] || kmux_test_fail "expected 1 tmux client before --new-tab, got $clients_before"

echo "=== 2. Running kmux --new-tab --workdir ==="
timeout 15 "$KMUX" --new-tab --workdir "$DIR_B" >"$LOGDIR/kmux-new-tab.log" 2>&1 || {
    kmux_test_dump_log "$LOGDIR/kmux-cli.log" 80
    kmux_test_dump_log "$LOGDIR/kmux-new-tab.log" 80
    kmux_test_fail "kmux --new-tab failed or timed out"
}

second_tab_ready() {
    local win_count
    win_count=$(tmux -S "$SOCKET" list-windows -t cli-e2e 2>/dev/null | wc -l)
    [[ "$win_count" -ge 2 ]]
}
if ! kmux_test_wait_until 15 "second tmux window from --new-tab" second_tab_ready; then
    kmux_test_dump_tmux "$SOCKET" cli-e2e
    kmux_test_dump_log "$LOGDIR/kmux-cli.log" 80
    kmux_test_dump_log "$LOGDIR/kmux-new-tab.log" 80
    kmux_test_fail "kmux --new-tab did not open a second tmux window"
fi

sleep 0.5
clients_after=$(tmux -S "$SOCKET" list-clients 2>/dev/null | wc -l)
if [[ "$clients_after" -ne 1 ]]; then
    kmux_test_dump_tmux "$SOCKET" cli-e2e
    kmux_test_fail "kmux --new-tab attached a duplicate tmux client (expected 1, got $clients_after)"
fi

new_tab_cwd=$(tmux -S "$SOCKET" list-panes -s -t cli-e2e -F '#{pane_current_path}' 2>/dev/null)
if ! grep -qxF "$DIR_B" <<<"$new_tab_cwd"; then
    kmux_test_dump_tmux "$SOCKET" cli-e2e
    kmux_test_fail "new tab did not open in '$DIR_B'; pane paths: $new_tab_cwd"
fi
echo "OK: --new-tab opened a second window in '$DIR_B' while keeping exactly 1 control client"

echo "=== 3. Testing --rsh ssh remote shell quoting against command injection ==="
REMOTE_SOCKET="$HOMEDIR/remote sock.sock"
PWNED_MARKER="$HOMEDIR/INJECTED_COMMAND_RAN"
INJECTION_SESSION="my work; touch $PWNED_MARKER"
kmux_test_register_tmux_socket "$REMOTE_SOCKET"

mkdir -p "$HOMEDIR/bin"
# Mimic real OpenSSH: join remote command argv with spaces and run via /bin/sh -c.
cat >"$HOMEDIR/bin/ssh" <<'SSH_EOF'
#!/usr/bin/env bash
set -euo pipefail
# Skip destination (and optional --)
if [[ "${1:-}" == "--" ]]; then
    shift
fi
shift
exec /bin/sh -c "$*"
SSH_EOF
chmod +x "$HOMEDIR/bin/ssh"

kmux_test_start "$LOGDIR/kmux-rsh-quote.log" \
    --rsh "$HOMEDIR/bin/ssh remote.invalid" \
    -S "$REMOTE_SOCKET" \
    -s "$INJECTION_SESSION"

remote_session_ready() {
    local names
    names=$(tmux -S "$REMOTE_SOCKET" list-sessions -F '#{session_name}' 2>/dev/null || true)
    grep -qxF "$INJECTION_SESSION" <<<"$names"
}
if ! kmux_test_wait_until 20 "remote session with spaces and semicolon" remote_session_ready; then
    kmux_test_dump_log "$LOGDIR/kmux-rsh-quote.log" 80
    tmux -S "$REMOTE_SOCKET" list-sessions -F '#{session_name}' >&2 2>&1 || true
    kmux_test_fail "quoted ssh remote tmux session did not start with exact name"
fi

if [[ -e "$PWNED_MARKER" ]]; then
    kmux_test_fail "REMOTE SHELL COMMAND INJECTION: $PWNED_MARKER was created!"
fi
echo "OK: ssh remote quoting preserved literal session name with spaces/semicolon and prevented injection"

kmux_test_pass "CLI --workdir, --new-tab single-bridge reuse, and SSH remote shell quoting all work end-to-end"
