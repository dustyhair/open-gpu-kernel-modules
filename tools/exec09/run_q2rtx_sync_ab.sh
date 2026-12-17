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
revalidation=
manifest_pending=
decision_pending=
linked_inventory=
process_collector_pid=
completed=0
cleanup_temporary()
{
    local cleanup_rc=$? command_rc completion
    completion=${completed:-0}
    trap - EXIT
    # Cleanup must continue after an individual failure.  In particular, a
    # failed temporary-file cleanup after publication must still revoke both
    # public PASS objects.
    set +e
    if [[ -n ${process_collector_pid:-} ]]; then
        kill "$process_collector_pid" 2>/dev/null
        wait "$process_collector_pid" 2>/dev/null
    fi
    for temporary in "${revalidation:-}" "${manifest_pending:-}" \
        "${decision_pending:-}" "${linked_inventory:-}"; do
        [[ -z $temporary ]] && continue
        rm -f -- "$temporary"
        command_rc=$?
        if (( command_rc != 0 && cleanup_rc == 0 )); then
            cleanup_rc=$command_rc
        fi
    done
    if (( cleanup_rc != 0 || ! completion )); then
        rm -f -- "$run_dir/decision.txt" "$run_dir/SHA256SUMS" \
            "$run_dir/.decision.pending" "$run_dir/.SHA256SUMS.pending"
        command_rc=$?
        if (( command_rc != 0 && cleanup_rc == 0 )); then
            cleanup_rc=$command_rc
        fi
    fi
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
snapshot_game_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$snapshot_game_fd")
snapshot_logs_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$snapshot_logs_fd")
snapshot_inputs_unchanged()
{
    local actual
    [[ $(stat -Lc '%d:%i' -- "$snapshot_game_dir") == \
       "$snapshot_game_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i' -- "$snapshot_logs_dir") == \
       "$snapshot_logs_identity" ]] || return 1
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

console_log=/proc/self/fd/$snapshot_logs_fd/console.log
proton_log=$raw_dir/steam-1089130.log
process_log=$raw_dir/process.log
process_pipe=$raw_dir/process.pipe
[[ ! -e $console_log ]]
[[ ! -e $proton_log ]]
[[ ! -e $process_log ]]
[[ ! -e $process_pipe ]]
# Precreate every workload log in root-owned, non-writable directories and
# keep descriptors to their exact inodes from before launch.  The player may
# write the two application logs but cannot replace their pathnames.
install -o "$player" -g "$player" -m 0600 /dev/null "$console_log"
install -o "$player" -g "$player" -m 0600 /dev/null "$proton_log"
exec {console_fd}<"$console_log"
exec {proton_log_fd}<"$proton_log"
umask 077
install -o root -g root -m 0600 /dev/null "$process_log"
mkfifo -m 0600 "$process_pipe"
# Descendants inherit only a pipe writer.  They can append diagnostics but
# cannot seek back and erase an earlier fault from the trusted capture.
exec {process_log_fd}<"$process_log"
exec {process_capture_fd}>"$process_log"
exec {process_guard_fd}<>"$process_pipe"
(
    exec {process_guard_fd}>&-
    exec cat -- "$process_pipe" >&"$process_capture_fd"
) &
process_collector_pid=$!
kill -0 "$process_collector_pid"
exec {process_write_fd}>"$process_pipe"
exec {process_guard_fd}>&-
exec {process_capture_fd}>&-
console_created_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$console_fd")
proton_created_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$proton_log_fd")
process_created_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$process_log_fd")
# Recheck the post-log tree.  A reviewed alias is now a regular independent
# copy; any symlink introduced or retargeted after capture fails here.
python3 "$script_dir/validate_snapshot_tree.py" --check-only \
    "$snapshot_game_dir" "$snapshot_proton_dir"
snapshot_inputs_unchanged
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
        "$snapshot_game_dir" "$snapshot_proton_dir"; then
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
set -e

# Pin and freeze the two application-owned logs immediately when the primary
# workload returns.  Waiting for any descendant-held process pipe must not
# give a seekable log writer time to redefine the accepted bytes.
initial_console_digest=$(sha256_descriptor "/proc/self/fd/$console_fd")
initial_proton_log_digest=$(sha256_descriptor "/proc/self/fd/$proton_log_fd")
chmod 0444 "$console_log" "$proton_log"
chown root:root "$console_log" "$proton_log"
printf 'PROCESS_RC=%s\n' "$rc"
source_directories_unchanged
snapshot_inputs_unchanged
[[ -f $console_log && ! -L $console_log ]]
[[ -f $proton_log && ! -L $proton_log ]]
[[ $(stat -Lc '%d:%i' -- "$console_log") == "$console_created_identity" ]]
[[ $(stat -Lc '%d:%i' -- "$proton_log") == "$proton_created_identity" ]]
[[ $(stat -c %h -- "$console_log") == 1 ]]
[[ $(stat -c %h -- "$proton_log") == 1 ]]

# EOF is the proof that no inherited workload writer remains.  Bound the wait
# so a leaked descriptor produces HOLD rather than hanging qualification.
for ((i = 0; i < 30; ++i)); do
    [[ ! -d /proc/$process_collector_pid ]] && break
    sleep 1
done
if [[ -d /proc/$process_collector_pid ]]; then
    echo 'HOLD process evidence writer survived collector deadline' >&2
    exit 4
fi
wait "$process_collector_pid"
process_collector_pid=

source_directories_unchanged
snapshot_inputs_unchanged
[[ -f $console_log && ! -L $console_log ]]
[[ -f $proton_log && ! -L $proton_log ]]
[[ -f $process_log && ! -L $process_log ]]
[[ $(stat -Lc '%d:%i' -- "$console_log") == "$console_created_identity" ]]
[[ $(stat -Lc '%d:%i' -- "$proton_log") == "$proton_created_identity" ]]
initial_process_log_digest=$(sha256_descriptor "/proc/self/fd/$process_log_fd")
chmod 0444 "$process_log"
chown root:root "$process_log"
[[ $(stat -c %h -- "$process_log") == 1 ]]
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

# Modes now prevent new writers.  Refuse the run if any thread retained a
# writable descriptor acquired before the freeze, or if any task descriptor
# table/fdinfo record needed for that decision cannot be inspected.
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
rm -- "$console_log" "$proton_log" "$process_log" "$process_pipe"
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
python3 "$script_dir/validate_q2rtx_logs.py" \
    --console "$run_dir/q2rtx-console.log" \
    --proton "$run_dir/steam-1089130.log" \
    --process "$run_dir/process.log" \
    --requested-sync "$requested_sync" \
    --timerefresh-out "$run_dir/timerefresh.txt" \
    --sync-proof-out "$run_dir/sync-proof.txt" \
    >"$run_dir/validation.json"

# Re-read the sealed logs after all extraction.  They are root-owned 0444
# files, and the writable-FD census proved that no earlier writer survived.
revalidation=$(mktemp "$output_dir/.${run_id}.validation.XXXXXX")
python3 "$script_dir/validate_q2rtx_logs.py" \
    --console "$run_dir/q2rtx-console.log" \
    --proton "$run_dir/steam-1089130.log" \
    --process "$run_dir/process.log" \
    --requested-sync "$requested_sync" >|"$revalidation"
cmp -s -- "$run_dir/validation.json" "$revalidation"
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
decision_pending=$(mktemp "$output_dir/.${run_id}.decision.XXXXXX")
printf 'RUN_PASS=%s\n' "$run_id" >"$decision_pending"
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
manifest_pending=$(mktemp "$output_dir/.${run_id}.SHA256SUMS.XXXXXX")
python3 "$script_dir/regular_file.py" build "$run_dir" \
    --exclude harness.log --exclude SHA256SUMS --exclude decision.txt \
    --expected "q2rtx-console.log=$console_digest" \
    --expected "steam-1089130.log=$proton_log_digest" \
    --expected "process.log=$process_log_digest" \
    --required input-pins.sha256 --required live-pids.txt \
    --required validation.json --required timerefresh.txt \
    --required sync-proof.txt >|"$manifest_pending"
decision_digest=$(sha256_file "$decision_pending")
printf '%s  decision.txt\n' "$decision_digest" >>"$manifest_pending"
manifest_digest=$(sha256_file "$manifest_pending")
install -o root -g root -m 0444 "$manifest_pending" \
    "$run_dir/.SHA256SUMS.pending"
install -o root -g root -m 0444 "$decision_pending" \
    "$run_dir/.decision.pending"
python3 "$script_dir/regular_file.py" verify \
    "$run_dir" "$run_dir/.SHA256SUMS.pending" \
    --alias decision.txt=.decision.pending \
    --expected-manifest "$manifest_digest"
mv -- "$run_dir/.SHA256SUMS.pending" "$run_dir/SHA256SUMS"
mv -- "$run_dir/.decision.pending" "$run_dir/decision.txt"
python3 "$script_dir/regular_file.py" verify \
    "$run_dir" "$run_dir/SHA256SUMS" \
    --expected-manifest "$manifest_digest"
cmp -s -- "$manifest_pending" "$run_dir/SHA256SUMS"
# Revalidate the exact published bytes after manifest installation.  A
# missing or replaced log cannot be hidden between the earlier validation and
# PASS publication.
python3 "$script_dir/validate_q2rtx_logs.py" \
    --console "$run_dir/q2rtx-console.log" \
    --proton "$run_dir/steam-1089130.log" \
    --process "$run_dir/process.log" \
    --requested-sync "$requested_sync" >|"$revalidation"
cmp -s -- "$run_dir/validation.json" "$revalidation"
python3 "$script_dir/regular_file.py" verify \
    "$run_dir" "$run_dir/SHA256SUMS" \
    --expected-manifest "$manifest_digest"
cmp -s -- "$manifest_pending" "$run_dir/SHA256SUMS"
sealed_evidence_unchanged
rm -f -- "$decision_pending" "$manifest_pending" \
    "$revalidation"
decision_pending=
manifest_pending=
revalidation=
printf 'RUN_PASS=%s\n' "$run_id"
completed=1
