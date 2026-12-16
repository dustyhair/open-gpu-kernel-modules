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
game=$game_dir/q2rtx.exe
game_dll=$game_dir/baseq2/gamex86_64.dll
run_id=$(printf '%02d-%s' "$ordinal" "$variant")
run_dir=$output_dir/$run_id

[[ $(id -u) == 0 ]]
[[ -S /tmp/.X11-unix/X1 ]]
[[ -d /run/user/$player_uid ]]
[[ -d $prefix ]]
[[ $(sha256sum "$game" | awk '{print $1}') == 2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58 ]]
[[ $(sha256sum "$game_dll" | awk '{print $1}') == 53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48 ]]
[[ $(sha256sum "$proton" | awk '{print $1}') == 6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97 ]]
[[ $(sha256sum "$shim" | awk '{print $1}') == bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199 ]]

[[ -d $output_dir ]]
[[ ! -e $run_dir ]]
mkdir -m 0755 "$run_dir"
chown "$player:$player" "$run_dir"
exec > >(tee "$run_dir/harness.log") 2>&1

live_q2_pids()
{
    local pid stat
    while read -r pid; do
        [[ -n $pid ]] || continue
        stat=$(ps -p "$pid" -o stat= 2>/dev/null || true)
        [[ $stat == Z* || -z $stat ]] || printf '%s\n' "$pid"
    done < <(pgrep -f '[q]2rtx.exe' || true)
}

[[ -z $(live_q2_pids) ]] || { echo 'HOLD q2rtx already running' >&2; exit 3; }

console_log=$game_dir/baseq2/logs/console.log
proton_log=$run_dir/steam-1089130.log
[[ ! -e $console_log ]]
[[ ! -e $proton_log ]]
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
for _ in $(seq 1 120); do game_args+=(+wait); done
game_args+=(+timerefresh)
for _ in $(seq 1 60); do game_args+=(+wait); done
game_args+=(+timerefresh +quit)

set +e
(
    cd "$game_dir"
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
        PROTON_LOG=1 PROTON_LOG_DIR="$run_dir" PROTON_USE_XALIA=0 \
        WINEDEBUG=-all SDL_AUDIODRIVER=dummy EXEC09_FORCE_DIRECT_GLX=1 \
        __GLX_VENDOR_LIBRARY_NAME=nvidia __GL_SYNC_TO_VBLANK=0 \
        LD_PRELOAD="$shim" \
        LD_LIBRARY_PATH=/opt/test/q2rtx-compat:/opt/test/nvidia-615.71.09-cuda:/opt/test/glx-force-direct/64:/opt/test/glx-force-direct/32:/opt/test/nvidia-615.71.09-compat32:/opt/custom/gfxzone/releases/1.0.0/gl:/usr/lib/x86_64-linux-gnu:/usr/lib/i386-linux-gnu:/opt/custom/gfxzone/releases/1.0.0/driver \
        "${sync_env[@]}" "$proton" waitforexitandrun "${game_args[@]}"
) >"$run_dir/process.log" 2>&1
rc=$?
set -e

[[ -f $console_log ]]
[[ -f $proton_log ]]
mv "$console_log" "$run_dir/q2rtx-console.log"
for _ in $(seq 1 30); do
    [[ -z $(live_q2_pids) ]] && break
    sleep 1
done
live_q2_pids >"$run_dir/live-pids.txt"
[[ ! -s $run_dir/live-pids.txt ]] || { echo 'HOLD live process survived' >&2; exit 4; }
[[ $rc == 0 ]]
grep -F 'Using VK_KHR_ray_query' "$run_dir/q2rtx-console.log"
grep -F 'FP16 support: yes' "$run_dir/q2rtx-console.log"
grep -F 'Loaded game library from .\baseq2\gamex86_64.dll' \
    "$run_dir/q2rtx-console.log"
grep -F 'Outer Base' "$run_dir/q2rtx-console.log"
grep -F '==== ShutdownGame ====' "$run_dir/q2rtx-console.log"
if grep -Eqi 'VK_ERROR_DEVICE_LOST|device lost|fatal error' \
        "$run_dir/q2rtx-console.log" "$run_dir/process.log"; then
    echo 'HOLD graphics fault in run output' >&2
    exit 5
fi
grep -E 'frames, +[0-9.]+ seconds: +[0-9.]+ fps|[0-9.]+ seconds \([0-9.]+ fps\)' \
    "$run_dir/q2rtx-console.log" >"$run_dir/timerefresh.txt"
[[ $(wc -l <"$run_dir/timerefresh.txt") -ge 2 ]]

if [[ $variant == A ]]; then
    grep -F 'wineserver: using server-side synchronization.' \
        "$run_dir/steam-1089130.log"
else
    if grep -F 'WARNING: Low file descriptor limit' \
            "$run_dir/steam-1089130.log"; then
        echo 'HOLD ESYNC request retained the low-FD warning' >&2
        exit 6
    fi
fi
grep -F 'wineserver: using server-side synchronization.' \
    "$run_dir/steam-1089130.log" >"$run_dir/sync-proof.txt"
printf 'REQUESTED_SYNC=%s\n' "$([[ $variant == A ]] && echo server || echo esync)"
printf 'OBSERVED_SYNC=server\n'
printf 'HOST_XID_CHECK=OUTSTANDING\n'

find "$run_dir" -maxdepth 1 -type f \
    ! -name harness.log ! -name SHA256SUMS -print0 | sort -z | \
    xargs -0 sha256sum >"$run_dir/SHA256SUMS"
printf 'RUN_PASS=%s\n' "$run_id"
