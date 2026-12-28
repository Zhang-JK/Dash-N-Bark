#!/usr/bin/env bash
# Watchdog: keep Dash-N-Bark running. Restarts the binary if it exits OR if it
# stops emitting liveness heartbeats (process alive but stuck — e.g. event
# loop deadlocked, gateway frozen, worker pool wedged).
#
# Usage: ./scripts/watchdog.sh                      run the watchdog
#        ./scripts/watchdog.sh --install-autostart  start it at every boot
#        ./scripts/watchdog.sh --remove-autostart   undo --install-autostart
# Run from the deploy root (the directory that contains ./bin and ./lib).
# Writes its own pid to logs/watchdog.pid so the deploy step can stop it cleanly.

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

BIN="./bin/Dash-N-Bark"
LOG_DIR="logs"
PIDFILE="$LOG_DIR/watchdog.pid"
MIN_UPTIME=30        # seconds; runs shorter than this count as a fast-fail
BACKOFF_START=2      # seconds
BACKOFF_MAX=300      # seconds
DNS_CHECK_HOST="discord.com"
DNS_RETRY_INTERVAL=5 # seconds

# Liveness heartbeat tuning. The bot writes two files:
#   logs/heartbeat.gateway  — touched on DPP's IO thread every 10s
#   logs/heartbeat.pool     — touched from the worker-pool ticker every ~5s
# If either file's mtime falls behind HEARTBEAT_STALE_SECS, we treat the bot
# as stuck. Before killing, we send SIGUSR1 so the bot's CrashHandler can
# write a per-thread stack trace to logs/deadlock_<pid>_<ts>.trace, then
# proceed with SIGTERM + SIGKILL fallback. The outer restart loop takes over.
HEARTBEAT_GATEWAY="$LOG_DIR/heartbeat.gateway"
HEARTBEAT_POOL="$LOG_DIR/heartbeat.pool"
HEARTBEAT_STALE_SECS=60
HEARTBEAT_CHECK_INTERVAL=15      # seconds between staleness polls
HEARTBEAT_GRACE_SECS=45          # don't enforce until this long after start
                                 # (gives the bot time to register commands etc.)
# Time we wait between SIGUSR1 (dump request) and SIGTERM. The bot's
# deadlock handler iterates /proc/self/task and signals each peer, so this
# needs to be long enough for all threads to ack — 3 seconds is plenty.
DEADLOCK_DUMP_GRACE_SECS=3

# Autostart is an @reboot line in the user's crontab: it needs no root and runs
# without anyone logging in. The marker identifies our line, so reinstalling
# replaces it and the user's other cron jobs are left alone.
AUTOSTART_MARKER="# dash-n-bark-autostart"

# Prints the user's crontab without our line. Fails if the crontab can't be
# read, so that callers never overwrite jobs they could not see.
other_cron_jobs() {
    local current
    if ! current=$(LC_ALL=C crontab -l 2>&1); then
        case "$current" in
            "no crontab for "*) return 0 ;;
        esac
        echo "[watchdog] cannot read crontab: $current" >&2
        return 1
    fi
    printf '%s\n' "$current" | grep -vF "$AUTOSTART_MARKER" || true
}

install_autostart() {
    if ! command -v crontab > /dev/null; then
        echo "[watchdog] crontab not found; install it with: sudo apt install cron" >&2
        return 1
    fi
    case "$ROOT" in
        *[\'\"\`\$\\%]*)
            echo "[watchdog] cannot autostart from a path with quotes, \$, \\ or %: $ROOT" >&2
            return 1 ;;
    esac
    local others entry
    others=$(other_cron_jobs) || return 1
    # A login shell gives the bot the same PATH as a deploy over ssh; cron's
    # own PATH is only /usr/bin:/bin.
    entry="@reboot exec bash -lc 'exec \"$ROOT/scripts/watchdog.sh\" --boot' $AUTOSTART_MARKER"
    printf '%s\n' "${others:+$others
}$entry" | crontab - || return 1
    echo "[watchdog] autostart installed: $entry"
    if command -v systemctl > /dev/null && ! systemctl is-enabled --quiet cron 2>/dev/null; then
        echo "[watchdog] WARNING: the cron service is not enabled, so nothing will start at boot;" \
             "run: sudo systemctl enable --now cron" >&2
    fi
}

remove_autostart() {
    command -v crontab > /dev/null || return 0
    local others
    others=$(other_cron_jobs) || return 1
    if [ -n "$others" ]; then
        printf '%s\n' "$others" | crontab - || return 1
    else
        crontab -r 2>/dev/null || true
    fi
    echo "[watchdog] autostart removed"
}

case "${1:-}" in
    "") ;;
    --install-autostart) install_autostart; exit ;;
    --remove-autostart)  remove_autostart; exit ;;
    --boot)
        # Re-exec without arguments: the deploy step finds running watchdogs by
        # the exact command line "bash ./scripts/watchdog.sh". Name bash here,
        # because exec would expand a bare script path to an absolute one.
        mkdir -p "$LOG_DIR"
        exec bash ./scripts/watchdog.sh >> "$LOG_DIR/watchdog_$(date +%Y%m%d_%H%M%S).log" 2>&1 ;;
    *)
        echo "usage: $0 [--install-autostart | --remove-autostart]" >&2
        exit 2 ;;
esac

mkdir -p "$LOG_DIR"
echo $$ > "$PIDFILE"

export LD_LIBRARY_PATH="$ROOT/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# Optional: enable kernel core dumps so post-mortem inspection is possible
# even if cpptrace's in-process handler crashes. Disabled by default since
# core files are large; uncomment if needed.
# ulimit -c unlimited

child_pid=0
monitor_pid=0
sleep_pid=0

# Returns 0 if the file exists and is fresher than HEARTBEAT_STALE_SECS, 1 otherwise.
heartbeat_fresh() {
    local f="$1"
    [ -f "$f" ] || return 1
    local mtime
    mtime=$(stat -c %Y "$f" 2>/dev/null) || return 1
    local now
    now=$(date +%s)
    [ $(( now - mtime )) -lt "$HEARTBEAT_STALE_SECS" ]
}

# Blocks until Discord's hostname resolves. If DNS is down while the bot starts,
# as it can be right after boot, the bot hangs with no gateway connection but
# fresh heartbeats, so the monitor below would never restart it (#69).
wait_for_dns() {
    local waiting=0
    while true; do
        # Backgrounded, like the backoff sleep, so SIGTERM is handled at once.
        getent ahosts "$DNS_CHECK_HOST" > /dev/null 2>&1 &
        sleep_pid=$!
        if wait "$sleep_pid"; then
            sleep_pid=0
            [ "$waiting" -eq 1 ] && echo "[watchdog] $(date -Is) DNS is up"
            return 0
        fi
        if [ "$waiting" -eq 0 ]; then
            echo "[watchdog] $(date -Is) waiting for DNS ($DNS_CHECK_HOST)"
            waiting=1
        fi
        sleep "$DNS_RETRY_INTERVAL" &
        sleep_pid=$!
        wait "$sleep_pid"
        sleep_pid=0
    done
}

# Background monitor: polls heartbeat files while the bot is running and kills
# the bot if either heartbeat goes stale, after first requesting a per-thread
# trace dump via SIGUSR1. Self-exits when the target pid is gone.
monitor_heartbeats() {
    local target_pid="$1"
    local started_at="$2"
    while kill -0 "$target_pid" 2>/dev/null; do
        sleep "$HEARTBEAT_CHECK_INTERVAL"
        local now
        now=$(date +%s)
        # Grace period after startup — files may not exist yet while DPP is
        # still connecting / registering commands.
        if [ $(( now - started_at )) -lt "$HEARTBEAT_GRACE_SECS" ]; then
            continue
        fi
        local stale=""
        if ! heartbeat_fresh "$HEARTBEAT_GATEWAY"; then
            stale="gateway"
        fi
        if ! heartbeat_fresh "$HEARTBEAT_POOL"; then
            stale="${stale:+$stale,}pool"
        fi
        if [ -n "$stale" ]; then
            echo "[watchdog] $(date -Is) heartbeat stale ($stale), requesting thread dump from pid=$target_pid" \
                | tee -a "$LOG_DIR/watchdog.log" >&2
            # Ask the bot to dump per-thread stack traces. The handler writes
            # logs/deadlock_<pid>_<ts>.trace and returns without exiting, so
            # give it a short window to finish before escalating. If the
            # process is so wedged it can't even service SIGUSR1, we proceed
            # anyway — the kill below will still take effect.
            kill -USR1 "$target_pid" 2>/dev/null || true
            sleep "$DEADLOCK_DUMP_GRACE_SECS"

            echo "[watchdog] $(date -Is) killing pid=$target_pid" \
                | tee -a "$LOG_DIR/watchdog.log" >&2
            # SIGTERM first so spdlog can flush; SIGKILL after a short grace.
            kill -TERM "$target_pid" 2>/dev/null || true
            for _ in $(seq 1 10); do
                kill -0 "$target_pid" 2>/dev/null || return 0
                sleep 0.5
            done
            kill -KILL "$target_pid" 2>/dev/null || true
            return 0
        fi
    done
}

shutdown() {
    if [ "$monitor_pid" -gt 0 ] && kill -0 "$monitor_pid" 2>/dev/null; then
        kill -TERM "$monitor_pid" 2>/dev/null || true
    fi
    if [ "$child_pid" -gt 0 ] && kill -0 "$child_pid" 2>/dev/null; then
        kill -TERM "$child_pid" 2>/dev/null || true
        for _ in $(seq 1 20); do
            kill -0 "$child_pid" 2>/dev/null || break
            sleep 0.5
        done
        kill -KILL "$child_pid" 2>/dev/null || true
    fi
    if [ "$sleep_pid" -gt 0 ]; then
        kill -TERM "$sleep_pid" 2>/dev/null || true
    fi
    # A newer watchdog may already own the pidfile; removing it would hide
    # that watchdog from the next deploy, which then starts a second one.
    [ "$(cat "$PIDFILE" 2>/dev/null)" = "$$" ] && rm -f "$PIDFILE"
    exit 0
}
trap shutdown TERM INT HUP

backoff="$BACKOFF_START"
while true; do
    wait_for_dns
    log="$LOG_DIR/output_$(date +%Y%m%d_%H%M%S).log"
    echo "[watchdog] $(date -Is) starting $BIN -> $log"
    started=$(date +%s)

    # Wipe any leftover heartbeat files from a previous run so the freshness
    # check can't pass on stale data while the new bot is still starting up.
    rm -f "$HEARTBEAT_GATEWAY" "$HEARTBEAT_POOL"

    "$BIN" >> "$log" 2>&1 &
    child_pid=$!

    # Spawn the heartbeat monitor in the background. It self-exits when the
    # child dies (whether by its own hand or because the monitor killed it).
    monitor_heartbeats "$child_pid" "$started" &
    monitor_pid=$!

    wait "$child_pid"
    rc=$?
    child_pid=0

    # Reap the monitor in case it's still polling.
    if [ "$monitor_pid" -gt 0 ] && kill -0 "$monitor_pid" 2>/dev/null; then
        kill -TERM "$monitor_pid" 2>/dev/null || true
        wait "$monitor_pid" 2>/dev/null || true
    fi
    monitor_pid=0

    ended=$(date +%s)
    uptime=$(( ended - started ))
    echo "[watchdog] $(date -Is) exited rc=$rc after ${uptime}s" | tee -a "$log"

    if [ "$uptime" -ge "$MIN_UPTIME" ]; then
        backoff="$BACKOFF_START"
    fi
    echo "[watchdog] restarting in ${backoff}s"
    # Sleep in the background so a SIGTERM runs the trap immediately instead
    # of after the (up to BACKOFF_MAX) foreground sleep finishes.
    sleep "$backoff" &
    sleep_pid=$!
    wait "$sleep_pid"
    sleep_pid=0
    backoff=$(( backoff * 2 ))
    [ "$backoff" -gt "$BACKOFF_MAX" ] && backoff="$BACKOFF_MAX"
done
