#!/bin/bash
# Run one pinned Quake II RTX synchronization treatment in an existing,
# already-qualified EXEC09 graphics session. This does not create the zone,
# mount a PCI view, start Xorg, or modify LX compatibility gates.
set -euo pipefail

variant=${1:?usage: run_q2rtx_sync_ab.sh A|B ORDINAL OUTPUT_DIR}
ordinal=${2:?usage: run_q2rtx_sync_ab.sh A|B ORDINAL OUTPUT_DIR}
output_dir=${3:?usage: run_q2rtx_sync_ab.sh A|B ORDINAL OUTPUT_DIR}

case "$variant" in
    A|B) ;;
    *) printf 'HOLD invalid variant %q\n' "$variant" >&2; exit 2 ;;
esac
case "$ordinal" in
    *[!0-9]*|'') printf 'HOLD invalid ordinal %q\n' "$ordinal" >&2; exit 2 ;;
esac

player=${EXEC09_PLAYER:-player}
player_uid=${EXEC09_PLAYER_UID:-1000}
player_gid=${EXEC09_PLAYER_GID:-1000}
display=${EXEC09_DISPLAY:-:1}
game_dir=${EXEC09_GAME_DIR:-/home/player/q2rtx-windows-1.8.1}
proton=${EXEC09_PROTON:-/home/player/.local/share/Steam/compatibilitytools.d/EXEC09-Proton11-Soldier/proton}
prefix=${EXEC09_PREFIX:-/home/player/q2rtx-proton-prefix}
shim=${EXEC09_MEMFD_SHIM:-/opt/test/memfd-shim.so}
logs_dir=$game_dir/baseq2/logs
script_dir=$(cd "$(dirname "$0")" && pwd -P)
run_id=$(printf '%02d-%s' "$ordinal" "$variant")

[[ $(id -u) == 0 ]]
[[ -S /tmp/.X11-unix/X1 ]]
[[ -d /run/user/$player_uid ]]
[[ -d $prefix ]]
[[ -r /proc/sys/fs/protected_hardlinks ]]
[[ $(</proc/sys/fs/protected_hardlinks) == 1 ]]
[[ $game_dir == /* && -d $game_dir && ! -L $game_dir ]]
[[ $(readlink -f -- "$game_dir") == "$game_dir" ]]
[[ -d $logs_dir && ! -L $logs_dir ]]
[[ $(cd "$logs_dir" && pwd -P) == "$logs_dir" ]]

# Pin the actual directories used by the workload and collector.  Rechecking
# path strings alone is insufficient if a directory is renamed and replaced
# with a symlink after preflight.
exec {game_fd}<"$game_dir"
exec {logs_fd}<"$logs_dir"
game_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$game_fd")
logs_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$logs_fd")
[[ $proton == /* && -f $proton && ! -L $proton ]]
[[ $shim == /* && -f $shim && ! -L $shim ]]
[[ $(readlink -f -- "$proton") == "$proton" ]]
[[ $(readlink -f -- "$shim") == "$shim" ]]

source_directories_unchanged()
{
    [[ -d $game_dir && ! -L $game_dir ]] || return 1
    [[ $(readlink -f -- "$game_dir") == "$game_dir" ]] || return 1
    [[ -d $logs_dir && ! -L $logs_dir ]] || return 1
    [[ $(cd "$logs_dir" && pwd -P) == "$logs_dir" ]] || return 1
    [[ $(stat -Lc '%d:%i' -- "$game_dir") == "$game_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i' -- "$logs_dir") == "$logs_identity" ]] || return 1
}

sha256_file()
{
    python3 "$script_dir/regular_file.py" hash "$1"
}

sha256_descriptor()
{
    local output
    output=$(sha256sum -- "$1") || return 1
    [[ $output =~ ^([0-9a-f]{64})[[:space:]] ]] || return 1
    printf '%s\n' "${BASH_REMATCH[1]}"
}

[[ -d $output_dir ]]
output_dir=$(cd "$output_dir" && pwd -P)
run_dir=$output_dir/$run_id
[[ ! -e $run_dir ]]
mkdir -m 0755 "$run_dir"
raw_dir=$run_dir/.workload
mkdir -m 0755 "$raw_dir"
# Keep harness evidence on the synchronous write path.  An asynchronous tee
# can fail after the shell has already printed RUN_PASS.
exec >"$run_dir/harness.log" 2>&1

exec 9>/run/exec09-q2rtx.lock
if ! flock -n 9; then
    echo 'HOLD another Q2RTX qualification owns the lock' >&2
    exit 3
fi

live_q2_pids()
{
    local pid stat rc pgrep_file ps_file diagnostic capture_fd
    local -a pids=() states=()
    local -A seen=()
    pgrep_file=$(mktemp "$run_dir/.pgrep.XXXXXX") || return 70
    if ! exec {capture_fd}>|"$pgrep_file"; then
        echo 'HOLD unable to open pgrep capture' >&2
        return 70
    fi
    set +e
    pgrep -f '[q]2rtx.exe' >&"$capture_fd" 2>&1
    rc=$?
    set -e
    if ! exec {capture_fd}>&-; then
        echo 'HOLD unable to close pgrep capture' >&2
        return 70
    fi
    if ! python3 - "$pgrep_file" <<'PY'
from pathlib import Path
import sys
data = Path(sys.argv[1]).read_bytes()
if b"\0" in data:
    raise SystemExit(1)
data.decode("ascii", errors="strict")
PY
    then
        echo 'HOLD pgrep emitted non-text bytes' >&2
        return 70
    fi
    mapfile -t pids <"$pgrep_file"
    if (( rc == 1 )); then
        if (( ${#pids[@]} != 0 )); then
            diagnostic=$(tr '\n' ' ' <"$pgrep_file")
            echo "HOLD pgrep returned no-match with output: $diagnostic" >&2
            return 70
        fi
        rm -f -- "$pgrep_file"
        return 0
    fi
    if (( rc != 0 )); then
        diagnostic=$(tr '\n' ' ' <"$pgrep_file")
        echo "HOLD pgrep failed with $rc: $diagnostic" >&2
        return 70
    fi
    if (( ${#pids[@]} == 0 )); then
        echo 'HOLD pgrep returned success without a pid' >&2
        return 70
    fi
    for pid in "${pids[@]}"; do
        if [[ ! $pid =~ ^[1-9][0-9]*$ ]] || [[ -n ${seen[$pid]:-} ]]; then
            echo "HOLD malformed or duplicate pgrep pid: $pid" >&2
            return 70
        fi
        seen[$pid]=1
        ps_file=$(mktemp "$run_dir/.ps.$pid.XXXXXX") || return 70
        if ! exec {capture_fd}>|"$ps_file"; then
            echo "HOLD unable to open ps capture for pid $pid" >&2
            return 70
        fi
        set +e
        ps -p "$pid" -o stat= >&"$capture_fd" 2>&1
        rc=$?
        set -e
        if ! exec {capture_fd}>&-; then
            echo "HOLD unable to close ps capture for pid $pid" >&2
            return 70
        fi
        if ! python3 - "$ps_file" <<'PY'
from pathlib import Path
import sys
data = Path(sys.argv[1]).read_bytes()
if b"\0" in data:
    raise SystemExit(1)
data.decode("ascii", errors="strict")
PY
        then
            echo "HOLD ps emitted non-text bytes for pid $pid" >&2
            return 70
        fi
        mapfile -t states <"$ps_file"
        if (( rc != 0 )); then
            if (( rc == 1 )) && [[ ! -d /proc/$pid ]] &&
                (( ${#states[@]} == 0 )); then
                rm -f -- "$ps_file"
                continue
            fi
            diagnostic=$(tr '\n' ' ' <"$ps_file")
            echo "HOLD ps failed for live pid $pid with $rc: $diagnostic" >&2
            return 70
        fi
        if (( ${#states[@]} != 1 )); then
            echo "HOLD multiline ps state for pid $pid" >&2
            return 70
        fi
        stat=${states[0]}
        stat=${stat#"${stat%%[![:space:]]*}"}
        stat=${stat%"${stat##*[![:space:]]}"}
        if [[ -z $stat || $stat == *[[:space:]]* ]]; then
            echo "HOLD whitespace in ps state for pid $pid: $stat" >&2
            return 70
        fi
        if [[ ! $stat =~ ^[DIRSTWXZIt](\<|N)?L?s?l?\+?$ ]]; then
            echo "HOLD malformed ps state for pid $pid: $stat" >&2
            return 70
        fi
        rm -f -- "$ps_file"
        if [[ $stat != Z* ]] && ! printf '%s\n' "$pid"; then
            echo "HOLD failed to record live pid $pid" >&2
            return 70
        fi
    done
    rm -f -- "$pgrep_file"
}

if ! live_before=$(live_q2_pids); then
    echo 'HOLD unable to inspect Q2RTX processes' >&2
    exit 3
fi
[[ -z $live_before ]] || { echo 'HOLD q2rtx already running' >&2; exit 3; }

# Execute a private root-controlled snapshot instead of merely checking the
# mutable source before and after the run.  The game and Proton both resolve
# additional files relative to their launch directories, so copying only the
# four pinned leaf files would not seal what the workload actually consumes.
input_dir=$run_dir/.inputs
snapshot_game_dir=$input_dir/game
snapshot_proton_dir=$input_dir/proton
snapshot_shim=$input_dir/memfd-shim.so
shim_exec_path=/run/exec09-q2rtx-$run_id-memfd-shim.so
shim_exec_created=0
manifest_pending=
decision_pending=
linked_inventory=
console_collector_pid=
proton_collector_pid=
process_collector_pid=
collector_watchdog_pid=
completed=0
cleanup_temporary()
{
    local cleanup_rc=$? command_rc completion
    completion=${completed:-0}
    trap - EXIT
    trap '' HUP INT TERM
    # Cleanup must continue after an individual failure.  In particular, a
    # failed temporary-file cleanup after publication must still revoke both
    # public PASS objects.
    set +e
    for collector in "${console_collector_pid:-}" \
        "${proton_collector_pid:-}" "${process_collector_pid:-}" \
        "${collector_watchdog_pid:-}"; do
        [[ -z $collector ]] && continue
        kill "$collector" 2>/dev/null
        wait "$collector" 2>/dev/null
    done
    for temporary in "${manifest_pending:-}" "${decision_pending:-}" \
        "${linked_inventory:-}"; do
        [[ -z $temporary ]] && continue
        rm -f -- "$temporary"
        command_rc=$?
        if (( command_rc != 0 && cleanup_rc == 0 )); then
            cleanup_rc=$command_rc
        fi
    done
    if (( completion )) && [[ -d ${input_dir:-} ]]; then
        find "$input_dir" -type d -exec chmod u+w {} +
        command_rc=$?
        if (( command_rc != 0 && cleanup_rc == 0 )); then
            cleanup_rc=$command_rc
        fi
        find "$input_dir" -depth -delete
        command_rc=$?
        if (( command_rc != 0 && cleanup_rc == 0 )); then
            cleanup_rc=$command_rc
        fi
    fi
    if (( shim_exec_created )); then
        rm -f -- "$shim_exec_path"
        command_rc=$?
        if (( command_rc != 0 && cleanup_rc == 0 )); then
            cleanup_rc=$command_rc
        fi
    fi
    # Publication is the last cleanup decision. Any earlier cleanup failure,
    # including a task input reappearing after publication, revokes PASS.
    if (( cleanup_rc != 0 || ! completion )); then
        rm -f -- "$run_dir/decision.txt" "$run_dir/SHA256SUMS" \
            "$run_dir/.decision.pending" "$run_dir/.SHA256SUMS.pending"
        command_rc=$?
        if (( command_rc != 0 && cleanup_rc == 0 )); then
            cleanup_rc=$command_rc
        fi
    fi
    exit "$cleanup_rc"
}
trap cleanup_temporary EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
proton_root=$(dirname -- "$proton")
proton_name=$(basename -- "$proton")
# Nobody except root may traverse partially copied inputs.  Open the tree only
# after every object is owned by root and non-writable.
mkdir -m 0700 "$input_dir" "$snapshot_game_dir" "$snapshot_proton_dir"
cp -a --reflink=never -- "$game_dir/." "$snapshot_game_dir/"
cp -a --reflink=never -- "$proton_root/." "$snapshot_proton_dir/"
cp -a --reflink=never -- "$shim" "$snapshot_shim"

# A preserved relative link may be used only when it resolves inside the
# copied tree, never into the mutable log tree.  Every link must resolve now;
# a link to a future output is not an immutable input.
python3 "$script_dir/validate_snapshot_tree.py" \
    "$snapshot_game_dir" "$snapshot_proton_dir"
chown -Rh root:root "$snapshot_game_dir" "$snapshot_proton_dir"
[[ -f $snapshot_shim && ! -L $snapshot_shim ]]
chown root:root "$snapshot_shim"
chmod 0555 "$snapshot_shim"
find "$snapshot_game_dir" "$snapshot_proton_dir" -type d -exec chmod 0555 {} +
find "$snapshot_game_dir" "$snapshot_proton_dir" -type f -exec chmod a-w {} +
snapshot_logs_dir=$snapshot_game_dir/baseq2/logs
[[ -d $snapshot_logs_dir && ! -L $snapshot_logs_dir ]]
find "$snapshot_logs_dir" -mindepth 1 -depth -delete
chown root:root "$snapshot_logs_dir"
chmod 0755 "$snapshot_logs_dir"
snapshot_proton=$snapshot_proton_dir/$proton_name
[[ -f $snapshot_game_dir/q2rtx.exe && ! -L $snapshot_game_dir/q2rtx.exe ]]
[[ -f $snapshot_game_dir/baseq2/gamex86_64.dll &&
   ! -L $snapshot_game_dir/baseq2/gamex86_64.dll ]]
[[ -f $snapshot_proton && ! -L $snapshot_proton ]]
[[ $(sha256_file "$snapshot_game_dir/q2rtx.exe") == \
   2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58 ]]
[[ $(sha256_file "$snapshot_game_dir/baseq2/gamex86_64.dll") == \
   53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48 ]]
[[ $(sha256_file "$snapshot_proton") == \
   6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97 ]]
[[ $(sha256_file "$snapshot_shim") == \
   bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199 ]]
source_directories_unchanged
chmod 0555 "$input_dir"
[[ ! -e $shim_exec_path ]]
shim_exec_created=1
install -o root -g root -m 0555 "$snapshot_shim" "$shim_exec_path"

exec {snapshot_game_fd}<"$snapshot_game_dir"
exec {snapshot_logs_fd}<"$snapshot_logs_dir"
exec {snapshot_proton_fd}<"$snapshot_proton_dir"
snapshot_game_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$snapshot_game_fd")
snapshot_logs_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$snapshot_logs_fd")
snapshot_proton_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$snapshot_proton_fd")
snapshot_inputs_unchanged()
{
    local actual
    [[ $(stat -Lc '%d:%i' -- "$snapshot_game_dir") == \
       "$snapshot_game_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i' -- "$snapshot_logs_dir") == \
       "$snapshot_logs_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i' -- "$snapshot_proton_dir") == \
       "$snapshot_proton_identity" ]] || return 1
    actual=$(sha256_file "$snapshot_game_dir/q2rtx.exe") || return 1
    [[ $actual == \
       2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58 ]] || return 1
    actual=$(sha256_file "$snapshot_game_dir/baseq2/gamex86_64.dll") || return 1
    [[ $actual == \
       53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48 ]] || return 1
    actual=$(sha256_file "$snapshot_proton") || return 1
    [[ $actual == \
       6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97 ]] || return 1
    actual=$(sha256_file "$snapshot_shim") || return 1
    [[ $actual == \
       bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199 ]] || return 1
    actual=$(sha256_file "$shim_exec_path") || return 1
    [[ $actual == \
       bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199 ]] || return 1
}
(
    cd "$input_dir"
    sha256sum game/q2rtx.exe game/baseq2/gamex86_64.dll \
        "proton/$proton_name" memfd-shim.so
) >"$run_dir/input-pins.sha256"

console_endpoint=/proc/self/fd/$snapshot_logs_fd/console.log
proton_endpoint=$raw_dir/steam-1089130.log
process_endpoint=$raw_dir/process.pipe
console_log=$raw_dir/q2rtx-console.capture
proton_log=$raw_dir/proton.capture
process_log=$raw_dir/process.capture
for path in "$console_endpoint" "$proton_endpoint" "$process_endpoint" \
    "$console_log" "$proton_log" "$process_log"; do
    [[ ! -e $path ]]
done
# Validate the immutable trees before adding the one expected workload FIFO.
python3 "$script_dir/validate_snapshot_tree.py" --check-only \
    "$snapshot_game_dir" "$snapshot_proton_dir"
snapshot_inputs_unchanged
umask 077
for capture in "$console_log" "$proton_log" "$process_log"; do
    install -o root -g root -m 0600 /dev/null "$capture"
done
mkfifo -m 0600 "$console_endpoint" "$proton_endpoint" "$process_endpoint"
chown root:root "$console_endpoint" "$proton_endpoint" "$process_endpoint"
# Q2RTX and Proton may open their endpoints by pathname, but must never gain a
# readable handle that can drain diagnostics before the trusted collectors.
# Root retains read access; the player receives write-only access through the
# non-owner permission bits.
chmod 0622 "$console_endpoint" "$proton_endpoint"
chmod 0600 "$process_endpoint"
[[ $(stat -Lc '%u:%g:%a' -- "$console_endpoint") == 0:0:622 ]]
[[ $(stat -Lc '%u:%g:%a' -- "$proton_endpoint") == 0:0:622 ]]
[[ $(stat -Lc '%u:%g:%a' -- "$process_endpoint") == 0:0:600 ]]
console_endpoint_identity=$(stat -Lc '%d:%i:%f:%h:%u:%g' -- "$console_endpoint")
proton_endpoint_identity=$(stat -Lc '%d:%i:%f:%h:%u:%g' -- "$proton_endpoint")
process_endpoint_identity=$(stat -Lc '%d:%i:%f:%h:%u:%g' -- "$process_endpoint")
endpoints_unchanged()
{
    [[ $(stat -Lc '%d:%i:%f:%h:%u:%g' -- "$console_endpoint") == \
       "$console_endpoint_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i:%f:%h:%u:%g' -- "$proton_endpoint") == \
       "$proton_endpoint_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i:%f:%h:%u:%g' -- "$process_endpoint") == \
       "$process_endpoint_identity" ]] || return 1
}

# Every workload-visible log is a FIFO.  Descendants may append diagnostics,
# but no workload descriptor can seek backward and erase an earlier fault.
# The parent holds guards until the primary process exits, while trusted cat
# collectors write the exact streams into root-owned regular files.
exec {console_guard_fd}<>"$console_endpoint"
exec {proton_guard_fd}<>"$proton_endpoint"
exec {process_guard_fd}<>"$process_endpoint"
exec {console_read_fd}<"$console_endpoint"
exec {proton_read_fd}<"$proton_endpoint"
exec {process_read_fd}<"$process_endpoint"
[[ $(stat -Lc '%d:%i:%f:%h:%u:%g' -- "/proc/self/fd/$console_read_fd") == \
   "$console_endpoint_identity" ]]
[[ $(stat -Lc '%d:%i:%f:%h:%u:%g' -- "/proc/self/fd/$proton_read_fd") == \
   "$proton_endpoint_identity" ]]
[[ $(stat -Lc '%d:%i:%f:%h:%u:%g' -- "/proc/self/fd/$process_read_fd") == \
   "$process_endpoint_identity" ]]
exec {console_capture_fd}>"$console_log"
exec {proton_capture_fd}>"$proton_log"
exec {process_capture_fd}>"$process_log"
exec {console_fd}<"$console_log"
exec {proton_log_fd}<"$proton_log"
exec {process_log_fd}<"$process_log"
(
    exec {console_guard_fd}>&- {proton_guard_fd}>&- {process_guard_fd}>&-
    exec {proton_read_fd}<&- {process_read_fd}<&-
    exec {proton_capture_fd}>&- {process_capture_fd}>&-
    exec {console_fd}>&- {proton_log_fd}>&- {process_log_fd}>&-
    exec cat <&"$console_read_fd" >&"$console_capture_fd"
) &
console_collector_pid=$!
(
    exec {console_guard_fd}>&- {proton_guard_fd}>&- {process_guard_fd}>&-
    exec {console_read_fd}<&- {process_read_fd}<&-
    exec {console_capture_fd}>&- {process_capture_fd}>&-
    exec {console_fd}>&- {proton_log_fd}>&- {process_log_fd}>&-
    exec cat <&"$proton_read_fd" >&"$proton_capture_fd"
) &
proton_collector_pid=$!
(
    exec {console_guard_fd}>&- {proton_guard_fd}>&- {process_guard_fd}>&-
    exec {console_read_fd}<&- {proton_read_fd}<&-
    exec {console_capture_fd}>&- {proton_capture_fd}>&-
    exec {console_fd}>&- {proton_log_fd}>&- {process_log_fd}>&-
    exec cat <&"$process_read_fd" >&"$process_capture_fd"
) &
process_collector_pid=$!
kill -0 "$console_collector_pid"
kill -0 "$proton_collector_pid"
kill -0 "$process_collector_pid"
# Reopen the already pinned FIFO inode with write-only access. Duplicating the
# O_RDWR guard would let an untrusted workload consume its own diagnostics
# before the trusted collector records them.
exec {process_write_fd}>"/proc/self/fd/$process_guard_fd"
[[ $(stat -Lc '%d:%i:%f:%h:%u:%g' -- "/proc/self/fd/$process_write_fd") == \
   "$process_endpoint_identity" ]]
process_write_flags=$(awk '$1 == "flags:" { print $2 }' \
    "/proc/self/fdinfo/$process_write_fd")
[[ $process_write_flags =~ ^[0-7]+$ ]]
(( (8#$process_write_flags & 3) == 1 ))
exec {console_read_fd}<&- {proton_read_fd}<&- {process_read_fd}<&-
exec {console_capture_fd}>&- {proton_capture_fd}>&- {process_capture_fd}>&-
console_created_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$console_fd")
proton_created_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$proton_log_fd")
process_created_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$process_log_fd")
if [[ $variant == A ]]; then
    nofile=65536
    sync_env=(PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1 WINEESYNC=0 WINEFSYNC=0)
else
    nofile=524288
    sync_env=(PROTON_NO_FSYNC=1 WINEESYNC=1 WINEFSYNC=0)
fi
ulimit -Sn "$nofile"
ulimit -Hn "$nofile"

game_args=(
    ./q2rtx.exe +set vid_fullscreen 0 +set vid_geometry 1280x720+100+100
    +set vid_vsync 0 +set drs_enable 0 +set cl_async 1 +set cl_maxfps 0
    +set r_maxfps 0 +set flt_enable 1 +set pt_num_bounce_rays 1
    +set scr_fps 1 +map demo1
)
for ((i = 0; i < 120; ++i)); do game_args+=(+wait); done
game_args+=(+timerefresh)
for ((i = 0; i < 60; ++i)); do game_args+=(+wait); done
game_args+=(+timerefresh +quit)

set +e
(
    if ! python3 "$script_dir/validate_snapshot_tree.py" --check-only \
        --allow-fifo baseq2/logs/console.log "$snapshot_game_dir"; then
        echo 'HOLD workload game snapshot acquired a mutable link' >&2
        exit 125
    fi
    if ! python3 "$script_dir/validate_snapshot_tree.py" --check-only \
        "$snapshot_proton_dir"; then
        echo 'HOLD workload snapshot acquired a mutable link' >&2
        exit 125
    fi
    if ! source_directories_unchanged; then
        echo 'HOLD workload source directories changed before launch' >&2
        exit 125
    fi
    if ! snapshot_inputs_unchanged; then
        echo 'HOLD workload input snapshot changed before launch' >&2
        exit 125
    fi
    if ! endpoints_unchanged; then
        echo 'HOLD workload FIFO endpoint changed before launch' >&2
        exit 125
    fi
    # These descriptors are parent-side EOF guards or trusted capture views.
    # The workload receives only its process-output writer.
    exec {console_guard_fd}>&- {proton_guard_fd}>&- {process_guard_fd}>&-
    exec {console_fd}>&- {proton_log_fd}>&- {process_log_fd}>&-
    if ! cd "/proc/self/fd/$snapshot_game_fd"; then
        echo 'HOLD unable to enter workload snapshot' >&2
        exit 125
    fi
    exec timeout --signal=TERM --kill-after=15s 180s \
        setpriv --reuid="$player_uid" --regid="$player_gid" --init-groups \
        env -u PROTON_NO_ESYNC \
        HOME="/home/$player" USER="$player" LOGNAME="$player" \
        DISPLAY="$display" XAUTHORITY="/home/$player/.Xauthority" \
        XDG_RUNTIME_DIR="/run/user/$player_uid" \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-exec09-steam \
        SteamAppId=1089130 SteamGameId=1089130 STEAM_COMPAT_APP_ID=1089130 \
        STEAM_COMPAT_DATA_PATH="$prefix" \
        STEAM_COMPAT_CLIENT_INSTALL_PATH="/home/$player/.local/share/Steam" \
        PROTON_LOG=1 PROTON_LOG_DIR="$raw_dir" PROTON_USE_XALIA=0 \
        WINEDEBUG=-all SDL_AUDIODRIVER=dummy EXEC09_FORCE_DIRECT_GLX=1 \
        __GLX_VENDOR_LIBRARY_NAME=nvidia __GL_SYNC_TO_VBLANK=0 \
        LD_PRELOAD="$shim_exec_path" \
        LD_LIBRARY_PATH=/opt/test/q2rtx-compat:/opt/test/nvidia-615.71.09-cuda:/opt/test/glx-force-direct/64:/opt/test/glx-force-direct/32:/opt/test/nvidia-615.71.09-compat32:/opt/custom/gfxzone/releases/1.0.0/gl:/usr/lib/x86_64-linux-gnu:/usr/lib/i386-linux-gnu:/opt/custom/gfxzone/releases/1.0.0/driver \
        "${sync_env[@]}" "$snapshot_proton" \
        waitforexitandrun "${game_args[@]}"
) >&"$process_write_fd" 2>&1
rc=$?
exec {process_write_fd}>&-
exec {console_guard_fd}>&- {proton_guard_fd}>&- {process_guard_fd}>&-
set -e

printf 'PROCESS_RC=%s\n' "$rc"
source_directories_unchanged
snapshot_inputs_unchanged

# EOF on all three FIFOs is the proof that no inherited workload writer
# remains. A watchdog turns a leaked descriptor into a failed collector rather
# than an unbounded wait. Do not poll /proc: an exited child remains there as a
# zombie until this shell reaps it.
(
    sleep 30
    kill "$console_collector_pid" "$proton_collector_pid" \
        "$process_collector_pid" 2>/dev/null
) &
collector_watchdog_pid=$!
collector_failure=0
for collector in "$console_collector_pid" "$proton_collector_pid" \
    "$process_collector_pid"; do
    if ! wait "$collector"; then
        collector_failure=1
    fi
done
kill "$collector_watchdog_pid" 2>/dev/null || true
wait "$collector_watchdog_pid" 2>/dev/null || true
collector_watchdog_pid=
if (( collector_failure )); then
    echo 'HOLD workload evidence writer survived or collector failed' >&2
    exit 4
fi
console_collector_pid=
proton_collector_pid=
process_collector_pid=

source_directories_unchanged
snapshot_inputs_unchanged
endpoints_unchanged
[[ -f $console_log && ! -L $console_log ]]
[[ -f $proton_log && ! -L $proton_log ]]
[[ -f $process_log && ! -L $process_log ]]
[[ $(stat -Lc '%d:%i' -- "$console_log") == "$console_created_identity" ]]
[[ $(stat -Lc '%d:%i' -- "$proton_log") == "$proton_created_identity" ]]
[[ $(stat -Lc '%d:%i' -- "$process_log") == "$process_created_identity" ]]
chmod 0444 "$console_log" "$proton_log" "$process_log"
[[ $(stat -c %h -- "$console_log") == 1 ]]
[[ $(stat -c %h -- "$proton_log") == 1 ]]
[[ $(stat -c %h -- "$process_log") == 1 ]]
initial_console_digest=$(sha256_descriptor "/proc/self/fd/$console_fd")
initial_proton_log_digest=$(sha256_descriptor "/proc/self/fd/$proton_log_fd")
initial_process_log_digest=$(sha256_descriptor "/proc/self/fd/$process_log_fd")
for ((i = 0; i < 30; ++i)); do
    if ! live_after=$(live_q2_pids); then
        echo 'HOLD unable to inspect Q2RTX processes after run' >&2
        exit 4
    fi
    [[ -z $live_after ]] && break
    sleep 1
done
if ! live_q2_pids >"$run_dir/live-pids.txt"; then
    echo 'HOLD final Q2RTX process inspection failed' >&2
    exit 4
fi
[[ ! -s $run_dir/live-pids.txt ]] || { echo 'HOLD live process survived' >&2; exit 4; }

# The FIFO EOF gate above is the primary writer proof. This independent census
# also rejects any unexpected writer to the root-owned capture files.
python3 "$script_dir/check_log_writers.py" \
    --identity "$console_created_identity" \
    --identity "$proton_created_identity" \
    --identity "$process_created_identity"

console_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$console_fd")
proton_log_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$proton_log_fd")
process_log_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$process_log_fd")
console_digest=$initial_console_digest
proton_log_digest=$initial_proton_log_digest
process_log_digest=$initial_process_log_digest
source_evidence_unchanged()
{
    [[ -f $console_log && ! -L $console_log &&
       $(stat -Lc '%d:%i:%s:%h' -- "$console_log") == "$console_identity" &&
       $(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$console_fd") == \
       "$console_identity" ]] || return 1
    [[ -f $proton_log && ! -L $proton_log &&
       $(stat -Lc '%d:%i:%s:%h' -- "$proton_log") == "$proton_log_identity" &&
       $(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$proton_log_fd") == \
       "$proton_log_identity" ]] || return 1
    [[ -f $process_log && ! -L $process_log &&
       $(stat -Lc '%d:%i:%s:%h' -- "$process_log") == \
       "$process_log_identity" &&
       $(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$process_log_fd") == \
       "$process_log_identity" ]] || return 1
    [[ $(sha256_descriptor "/proc/self/fd/$console_fd") == \
       "$console_digest" ]] || return 1
    [[ $(sha256_descriptor "/proc/self/fd/$proton_log_fd") == \
       "$proton_log_digest" ]] || return 1
    [[ $(sha256_descriptor "/proc/self/fd/$process_log_fd") == \
       "$process_log_digest" ]] || return 1
}
source_directories_unchanged
source_evidence_unchanged
snapshot_inputs_unchanged
# Copy the now-quiescent workload output into root-owned, read-only evidence
# files.  Validation and sealing never operate on player-writable sources.
chmod 0555 "$raw_dir"
install -o root -g root -m 0444 "/proc/self/fd/$console_fd" \
    "$run_dir/q2rtx-console.log"
install -o root -g root -m 0444 "/proc/self/fd/$proton_log_fd" \
    "$run_dir/steam-1089130.log"
install -o root -g root -m 0444 "/proc/self/fd/$process_log_fd" \
    "$run_dir/process.log"
sealed_console_identity=$(stat -Lc '%d:%i:%s:%f:%u:%g' -- \
    "$run_dir/q2rtx-console.log")
sealed_proton_identity=$(stat -Lc '%d:%i:%s:%f:%u:%g' -- \
    "$run_dir/steam-1089130.log")
sealed_process_identity=$(stat -Lc '%d:%i:%s:%f:%u:%g' -- \
    "$run_dir/process.log")
sealed_evidence_unchanged()
{
    [[ $(stat -Lc '%d:%i:%s:%f:%u:%g' -- \
        "$run_dir/q2rtx-console.log") == "$sealed_console_identity" ]] ||
        return 1
    [[ $(stat -Lc '%d:%i:%s:%f:%u:%g' -- \
        "$run_dir/steam-1089130.log") == "$sealed_proton_identity" ]] ||
        return 1
    [[ $(stat -Lc '%d:%i:%s:%f:%u:%g' -- \
        "$run_dir/process.log") == "$sealed_process_identity" ]] || return 1
    [[ $(sha256_file "$run_dir/q2rtx-console.log") == \
        "$console_digest" ]] || return 1
    [[ $(sha256_file "$run_dir/steam-1089130.log") == \
        "$proton_log_digest" ]] || return 1
    [[ $(sha256_file "$run_dir/process.log") == \
        "$process_log_digest" ]] || return 1
}
[[ $(sha256_file "$run_dir/q2rtx-console.log") == "$console_digest" ]]
[[ $(sha256_file "$run_dir/steam-1089130.log") == "$proton_log_digest" ]]
[[ $(sha256_file "$run_dir/process.log") == "$process_log_digest" ]]
source_evidence_unchanged
rm -- "$console_endpoint" "$proton_endpoint" "$process_endpoint" \
    "$console_log" "$proton_log" "$process_log"
[[ $(stat -Lc %h -- "/proc/self/fd/$console_fd") == 0 ]]
[[ $(stat -Lc %h -- "/proc/self/fd/$proton_log_fd") == 0 ]]
[[ $(stat -Lc %h -- "/proc/self/fd/$process_log_fd") == 0 ]]
rmdir -- "$raw_dir"
find "$input_dir" -type d -exec chmod u+w {} +
find "$input_dir" -depth -delete
[[ ! -e $input_dir ]]
rm -- "$shim_exec_path"
shim_exec_created=0
[[ ! -e $shim_exec_path ]]
[[ $rc == 0 ]]
requested_sync=$([[ $variant == A ]] && echo server || echo esync)
# Create the validator outputs before invoking it. JSON is written through a
# pinned descriptor; the two derived files use the nonblocking regular-file
# writer and are bound to that validated JSON.
for validator_output in validation.json timerefresh.txt sync-proof.txt; do
    install -o root -g root -m 0600 /dev/null "$run_dir/$validator_output"
done
exec {validation_fd}<>"$run_dir/validation.json"
python3 "$script_dir/validate_q2rtx_logs.py" \
    --console "$run_dir/q2rtx-console.log" \
    --proton "$run_dir/steam-1089130.log" \
    --process "$run_dir/process.log" \
    --requested-sync "$requested_sync" \
    >"/proc/self/fd/$validation_fd"
sealed_validation=$(python3 "$script_dir/regular_file.py" seal-validation-fd \
    "$validation_fd" "$run_dir/timerefresh.txt" \
    "$run_dir/sync-proof.txt")
read -r validation_digest timerefresh_digest sync_proof_digest \
    <<<"$sealed_validation"
[[ $validation_digest =~ ^[0-9a-f]{64}$ ]]
[[ $timerefresh_digest =~ ^[0-9a-f]{64}$ ]]
[[ $sync_proof_digest =~ ^[0-9a-f]{64}$ ]]
exec {validation_fd}>&-
chmod 0444 "$run_dir/validation.json" "$run_dir/timerefresh.txt" \
    "$run_dir/sync-proof.txt"
expected_input_pins_digest=$(printf '%s  %s\n' \
    2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58 \
    game/q2rtx.exe \
    53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48 \
    game/baseq2/gamex86_64.dll \
    6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97 \
    "proton/$proton_name" \
    bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199 \
    memfd-shim.so | sha256sum | awk '{print $1}')
input_pins_digest=$(sha256_file "$run_dir/input-pins.sha256")
[[ $input_pins_digest == "$expected_input_pins_digest" ]]
live_pids_digest=e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
[[ $(sha256_file "$run_dir/live-pids.txt") == "$live_pids_digest" ]]

# Re-read the sealed logs after all extraction. Compare the exact validator
# bytes in memory rather than through another replaceable temporary path.
revalidation_digest=$(python3 "$script_dir/validate_q2rtx_logs.py" \
    --console "$run_dir/q2rtx-console.log" \
    --proton "$run_dir/steam-1089130.log" \
    --process "$run_dir/process.log" \
    --requested-sync "$requested_sync" | sha256sum | awk '{print $1}')
[[ $revalidation_digest == "$validation_digest" ]]
source_directories_unchanged
[[ ! -e $input_dir ]]
[[ $(stat -Lc '%d:%i:%s:%f:%u:%g' -- "$run_dir/q2rtx-console.log") == \
   "$sealed_console_identity" ]]
[[ $(stat -Lc '%d:%i:%s:%f:%u:%g' -- "$run_dir/steam-1089130.log") == \
   "$sealed_proton_identity" ]]
[[ $(stat -Lc '%d:%i:%s:%f:%u:%g' -- "$run_dir/process.log") == \
   "$sealed_process_identity" ]]

# The machine-readable decision is itself sealed.  Build a relative manifest
# only after every validation gate has passed, so a failed run never leaves a
# PASS decision or a published SHA256SUMS behind.
linked_inventory=$(mktemp "$output_dir/.${run_id}.links.XXXXXX")
if ! find "$run_dir" -maxdepth 1 \( -type l -o -type f -links +1 \) \
        -print -quit >|"$linked_inventory"; then
    echo 'HOLD unable to inspect evidence links' >&2
    exit 5
fi
if [[ -s $linked_inventory ]]; then
    echo 'HOLD linked evidence entry' >&2
    exit 5
fi
rm -f -- "$linked_inventory"
linked_inventory=
decision_pending=$run_dir/.decision.pending
manifest_pending=$run_dir/.SHA256SUMS.pending
install -o root -g root -m 0600 /dev/null "$decision_pending"
install -o root -g root -m 0600 /dev/null "$manifest_pending"
# The decision digest is derived from the fixed run identity, then written by
# a nonblocking descriptor-first helper. It never trusts mutable pending bytes.
decision_digest=$(printf 'RUN_PASS=%s\n' "$run_id" | \
    python3 "$script_dir/regular_file.py" write "$decision_pending")
manifest_digest=$(python3 "$script_dir/regular_file.py" build "$run_dir" \
    --exclude harness.log --exclude SHA256SUMS --exclude decision.txt \
    --exclude .SHA256SUMS.pending --exclude .decision.pending --exact \
    --expected "q2rtx-console.log=$console_digest" \
    --expected "steam-1089130.log=$proton_log_digest" \
    --expected "process.log=$process_log_digest" \
    --expected "input-pins.sha256=$input_pins_digest" \
    --expected "live-pids.txt=$live_pids_digest" \
    --expected "validation.json=$validation_digest" \
    --expected "timerefresh.txt=$timerefresh_digest" \
    --expected "sync-proof.txt=$sync_proof_digest" \
    --synthetic "decision.txt=$decision_digest" \
    --output "$manifest_pending")
chmod 0444 "$manifest_pending" "$decision_pending"
python3 "$script_dir/regular_file.py" verify \
    "$run_dir" "$manifest_pending" \
    --alias decision.txt=.decision.pending \
    --exact --allow-extra harness.log \
    --allow-extra .SHA256SUMS.pending \
    --expected-manifest "$manifest_digest"
mv -- "$manifest_pending" "$run_dir/SHA256SUMS"
manifest_pending=
python3 "$script_dir/regular_file.py" verify \
    "$run_dir" "$run_dir/SHA256SUMS" \
    --alias decision.txt=.decision.pending \
    --exact --allow-extra harness.log --allow-extra SHA256SUMS \
    --expected-manifest "$manifest_digest"
# Revalidate the exact published bytes after manifest installation.  A
# missing or replaced log cannot be hidden between the earlier validation and
# PASS publication.
revalidation_digest=$(python3 "$script_dir/validate_q2rtx_logs.py" \
    --console "$run_dir/q2rtx-console.log" \
    --proton "$run_dir/steam-1089130.log" \
    --process "$run_dir/process.log" \
    --requested-sync "$requested_sync" | sha256sum | awk '{print $1}')
[[ $revalidation_digest == "$validation_digest" ]]
python3 "$script_dir/regular_file.py" verify \
    "$run_dir" "$run_dir/SHA256SUMS" \
    --alias decision.txt=.decision.pending \
    --exact --allow-extra harness.log --allow-extra SHA256SUMS \
    --expected-manifest "$manifest_digest"
sealed_evidence_unchanged
mv -- "$decision_pending" "$run_dir/decision.txt"
decision_pending=
python3 "$script_dir/regular_file.py" verify \
    "$run_dir" "$run_dir/SHA256SUMS" \
    --exact --allow-extra harness.log --allow-extra SHA256SUMS \
    --expected-manifest "$manifest_digest"
printf 'RUN_PASS=%s\n' "$run_id"
completed=1
