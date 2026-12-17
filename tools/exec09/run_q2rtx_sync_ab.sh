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
game_path=/proc/self/fd/$game_fd/q2rtx.exe
game_dll_path=/proc/self/fd/$game_fd/baseq2/gamex86_64.dll
[[ $proton == /* && -f $proton && ! -L $proton ]]
[[ $shim == /* && -f $shim && ! -L $shim ]]
[[ $(readlink -f -- "$proton") == "$proton" ]]
[[ $(readlink -f -- "$shim") == "$shim" ]]
exec {game_exe_fd}<"$game_path"
exec {game_dll_fd}<"$game_dll_path"
exec {proton_fd}<"$proton"
exec {shim_fd}<"$shim"
game_file_identity=$(stat -Lc '%d:%i:%s' -- "/proc/self/fd/$game_exe_fd")
game_dll_identity=$(stat -Lc '%d:%i:%s' -- "/proc/self/fd/$game_dll_fd")
proton_identity=$(stat -Lc '%d:%i:%s' -- "/proc/self/fd/$proton_fd")
shim_identity=$(stat -Lc '%d:%i:%s' -- "/proc/self/fd/$shim_fd")
[[ $(sha256sum "/proc/self/fd/$game_exe_fd" | awk '{print $1}') == 2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58 ]]
[[ $(sha256sum "/proc/self/fd/$game_dll_fd" | awk '{print $1}') == 53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48 ]]
[[ $(sha256sum "/proc/self/fd/$proton_fd" | awk '{print $1}') == 6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97 ]]
[[ $(sha256sum "/proc/self/fd/$shim_fd" | awk '{print $1}') == bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199 ]]

source_directories_unchanged()
{
    [[ -d $game_dir && ! -L $game_dir ]] || return 1
    [[ $(readlink -f -- "$game_dir") == "$game_dir" ]] || return 1
    [[ -d $logs_dir && ! -L $logs_dir ]] || return 1
    [[ $(cd "$logs_dir" && pwd -P) == "$logs_dir" ]] || return 1
    [[ $(stat -Lc '%d:%i' -- "$game_dir") == "$game_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i' -- "$logs_dir") == "$logs_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i:%s' -- "$game_dir/q2rtx.exe") == \
       "$game_file_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i:%s' -- "$game_dir/baseq2/gamex86_64.dll") == \
       "$game_dll_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i:%s' -- "$proton") == "$proton_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i:%s' -- "$shim") == "$shim_identity" ]] || return 1
    [[ $(sha256sum "/proc/self/fd/$game_exe_fd" | awk '{print $1}') == \
       2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58 ]] || return 1
    [[ $(sha256sum "/proc/self/fd/$game_dll_fd" | awk '{print $1}') == \
       53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48 ]] || return 1
    [[ $(sha256sum "/proc/self/fd/$proton_fd" | awk '{print $1}') == \
       6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97 ]] || return 1
    [[ $(sha256sum "/proc/self/fd/$shim_fd" | awk '{print $1}') == \
       bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199 ]] || return 1
}

[[ -d $output_dir ]]
output_dir=$(cd "$output_dir" && pwd -P)
run_dir=$output_dir/$run_id
[[ ! -e $run_dir ]]
mkdir -m 0755 "$run_dir"
raw_dir=$run_dir/.workload
mkdir -m 0755 "$raw_dir"
chown "$player:$player" "$raw_dir"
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
proton_root=$(dirname -- "$proton")
proton_name=$(basename -- "$proton")
mkdir -m 0755 "$input_dir" "$snapshot_game_dir" "$snapshot_proton_dir"
cp -a --reflink=never -- "$game_dir/." "$snapshot_game_dir/"
cp -a --reflink=never -- "$proton_root/." "$snapshot_proton_dir/"
install -o root -g root -m 0555 -- "/proc/self/fd/$shim_fd" "$snapshot_shim"

# A preserved relative link may be used only when it resolves inside the
# copied tree.  Absolute or escaping links would reintroduce mutable inputs.
python3 - "$snapshot_game_dir" "$snapshot_proton_dir" <<'PY'
from pathlib import Path
import sys

for spelling in sys.argv[1:]:
    root = Path(spelling).resolve(strict=True)
    for path in root.rglob("*"):
        if path.is_symlink():
            try:
                path.resolve(strict=True).relative_to(root)
            except (OSError, ValueError):
                raise SystemExit(f"HOLD escaping input symlink: {path}")
        elif not (path.is_file() or path.is_dir()):
            raise SystemExit(f"HOLD special input object: {path}")
PY
chown -Rh root:root "$snapshot_game_dir" "$snapshot_proton_dir"
find "$snapshot_game_dir" "$snapshot_proton_dir" -type d -exec chmod 0555 {} +
find "$snapshot_game_dir" "$snapshot_proton_dir" -type f -exec chmod a-w {} +
snapshot_logs_dir=$snapshot_game_dir/baseq2/logs
[[ -d $snapshot_logs_dir && ! -L $snapshot_logs_dir ]]
find "$snapshot_logs_dir" -mindepth 1 -depth -delete
chown "$player:$player" "$snapshot_logs_dir"
chmod 0770 "$snapshot_logs_dir"
snapshot_proton=$snapshot_proton_dir/$proton_name
[[ -f $snapshot_game_dir/q2rtx.exe && ! -L $snapshot_game_dir/q2rtx.exe ]]
[[ -f $snapshot_game_dir/baseq2/gamex86_64.dll &&
   ! -L $snapshot_game_dir/baseq2/gamex86_64.dll ]]
[[ -f $snapshot_proton && ! -L $snapshot_proton ]]
[[ $(sha256sum "$snapshot_game_dir/q2rtx.exe" | awk '{print $1}') == \
   2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58 ]]
[[ $(sha256sum "$snapshot_game_dir/baseq2/gamex86_64.dll" | awk '{print $1}') == \
   53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48 ]]
[[ $(sha256sum "$snapshot_proton" | awk '{print $1}') == \
   6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97 ]]
[[ $(sha256sum "$snapshot_shim" | awk '{print $1}') == \
   bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199 ]]
source_directories_unchanged

exec {snapshot_game_fd}<"$snapshot_game_dir"
exec {snapshot_logs_fd}<"$snapshot_logs_dir"
snapshot_game_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$snapshot_game_fd")
snapshot_logs_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$snapshot_logs_fd")
snapshot_inputs_unchanged()
{
    [[ $(stat -Lc '%d:%i' -- "$snapshot_game_dir") == \
       "$snapshot_game_identity" ]] || return 1
    [[ $(stat -Lc '%d:%i' -- "$snapshot_logs_dir") == \
       "$snapshot_logs_identity" ]] || return 1
    [[ $(sha256sum "$snapshot_game_dir/q2rtx.exe" | awk '{print $1}') == \
       2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58 ]] || return 1
    [[ $(sha256sum "$snapshot_game_dir/baseq2/gamex86_64.dll" | awk '{print $1}') == \
       53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48 ]] || return 1
    [[ $(sha256sum "$snapshot_proton" | awk '{print $1}') == \
       6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97 ]] || return 1
    [[ $(sha256sum "$snapshot_shim" | awk '{print $1}') == \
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
[[ ! -e $console_log ]]
[[ ! -e $proton_log ]]
[[ ! -e $process_log ]]
# Create the process log as root before launch and keep the workload on this
# exact inode.  Opening the pathname only after the workload exits would let a
# player-owned directory rotation substitute a different log.
umask 077
exec {process_write_fd}>"$process_log"
process_created_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$process_write_fd")
if [[ $variant == A ]]; then
    nofile=65536
    sync_env=(PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1 WINEESYNC=0 WINEFSYNC=0)
else
    nofile=524288
    sync_env=(PROTON_NO_FSYNC=1 WINEESYNC=1 WINEFSYNC=0)
fi
ulimit -Hn "$nofile"
ulimit -Sn "$nofile"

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
    if ! source_directories_unchanged; then
        echo 'HOLD workload source directories changed before launch' >&2
        exit 125
    fi
    snapshot_inputs_unchanged
    cd "/proc/self/fd/$snapshot_game_fd"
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
        LD_PRELOAD="$snapshot_shim" \
        LD_LIBRARY_PATH=/opt/test/q2rtx-compat:/opt/test/nvidia-615.71.09-cuda:/opt/test/glx-force-direct/64:/opt/test/glx-force-direct/32:/opt/test/nvidia-615.71.09-compat32:/opt/custom/gfxzone/releases/1.0.0/gl:/usr/lib/x86_64-linux-gnu:/usr/lib/i386-linux-gnu:/opt/custom/gfxzone/releases/1.0.0/driver \
        "${sync_env[@]}" "$snapshot_proton" \
        waitforexitandrun "${game_args[@]}"
) >&"$process_write_fd" 2>&1
rc=$?
exec {process_write_fd}>&-
set -e
printf 'PROCESS_RC=%s\n' "$rc"

source_directories_unchanged
snapshot_inputs_unchanged
[[ -f $console_log && ! -L $console_log ]]
[[ -f $proton_log && ! -L $proton_log ]]
[[ -f $process_log && ! -L $process_log ]]
[[ $(stat -c %h -- "$console_log") == 1 ]]
[[ $(stat -c %h -- "$proton_log") == 1 ]]
[[ $(stat -c %h -- "$process_log") == 1 ]]
[[ $(stat -Lc '%d:%i' -- "$process_log") == "$process_created_identity" ]]
exec {console_fd}<"$console_log"
exec {proton_log_fd}<"$proton_log"
exec {process_log_fd}<"$process_log"
console_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$console_fd")
proton_log_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$proton_log_fd")
process_log_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$process_log_fd")
console_digest=$(sha256sum "/proc/self/fd/$console_fd" | awk '{print $1}')
proton_log_digest=$(sha256sum "/proc/self/fd/$proton_log_fd" | awk '{print $1}')
process_log_digest=$(sha256sum "/proc/self/fd/$process_log_fd" | awk '{print $1}')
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
    [[ $(sha256sum "/proc/self/fd/$console_fd" | awk '{print $1}') == \
       "$console_digest" ]] || return 1
    [[ $(sha256sum "/proc/self/fd/$proton_log_fd" | awk '{print $1}') == \
       "$proton_log_digest" ]] || return 1
    [[ $(sha256sum "/proc/self/fd/$process_log_fd" | awk '{print $1}') == \
       "$process_log_digest" ]] || return 1
}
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
[[ $(sha256sum "/proc/self/fd/$console_fd" | awk '{print $1}') == \
   $(sha256sum "$run_dir/q2rtx-console.log" | awk '{print $1}') ]]
[[ $(sha256sum "/proc/self/fd/$proton_log_fd" | awk '{print $1}') == \
   $(sha256sum "$run_dir/steam-1089130.log" | awk '{print $1}') ]]
[[ $(sha256sum "/proc/self/fd/$process_log_fd" | awk '{print $1}') == \
   $(sha256sum "$run_dir/process.log" | awk '{print $1}') ]]
source_evidence_unchanged
rm -- "$console_log" "$proton_log" "$process_log"
rmdir -- "$raw_dir"
find "$input_dir" -type d -exec chmod u+w {} +
find "$input_dir" -depth -delete
[[ ! -e $input_dir ]]
[[ $rc == 0 ]]
requested_sync=$([[ $variant == A ]] && echo server || echo esync)
python3 "$script_dir/validate_q2rtx_logs.py" \
    --console "$run_dir/q2rtx-console.log" \
    --proton "$run_dir/steam-1089130.log" \
    --process "$run_dir/process.log" \
    --requested-sync "$requested_sync" >"$run_dir/validation.json"
grep -E '[0-9.]+ seconds \([0-9.]+ fps\)' \
    "$run_dir/q2rtx-console.log" >"$run_dir/timerefresh.txt"
grep -F 'wineserver: using server-side synchronization.' \
    "$run_dir/steam-1089130.log" >"$run_dir/sync-proof.txt"

linked_inventory=$(mktemp "$run_dir/.links.XXXXXX")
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

find "$run_dir" -maxdepth 1 -type f \
    ! -name harness.log ! -name SHA256SUMS -print0 | sort -z | \
    xargs -0 sha256sum >"$run_dir/SHA256SUMS"

# Re-read the sealed logs after all extraction and manifest work.  A late
# workload flush must invalidate the first decision rather than become part of
# a newly hashed, unvalidated evidence set.
revalidation=$(mktemp "$output_dir/.${run_id}.validation.XXXXXX")
trap 'rm -f -- "${revalidation:-}"' EXIT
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
# This is deliberately the final evidence read before publication.
(cd / && sha256sum -c "$run_dir/SHA256SUMS")
rm -f -- "$revalidation"
trap - EXIT
printf 'RUN_PASS=%s\n' "$run_id"
