# Sourced by run_game.sh and run_sandbox.sh: what differs between Windows (Git Bash) and
# Linux, where the game runs with Proton through umu-launcher, as the AppImage runs it
# (linux/appimage/AppRun).
#
# Environment:
#   DAO_SOUND=1          play the game's sound (otherwise the scripts set DAO_MUTE=1: SDL's
#                        dummy audio device, which takes the audio at the real rate)
# Linux environment:
#   DAO_PROTON=<folder>  the Proton (default: the newest Proton 9 or later in Steam's
#                        libraries, else Proton Experimental, else umu-launcher's UMU-Proton)
#   DAO_WINDOW=1         show the window (by default the game runs in a headless gamescope:
#                        no window, and an HDR display for the game's HDR output)
#   DAO_TEST_SIZE=WxH    the headless display's size (default 2560x1440)
#   The Wine prefix is the AppImage's: ${XDG_DATA_HOME:-~/.local/share}/DAORecomp/prefix.

case "$(uname -s)" in
MINGW* | MSYS* | CYGWIN*) DAO_WINDOWS=1 ;;
*) DAO_WINDOWS= ;;
esac

# The executable when EXE isn't set: a build's, else the installer's build.
default_exe() {
    for e in build/DAORecomp/DAORecomp.exe build/installer/release/DAORecomp/DAORecomp.exe; do
        [ -f "$e" ] && { echo "$e"; return; }
    done
    echo build/DAORecomp/DAORecomp.exe
}

# Whether the game is running (someone may be playing).
game_running() {
    if [ -n "$DAO_WINDOWS" ]; then
        tasklist 2>/dev/null | grep -qi "daorecomp.exe"
    else
        pgrep -i -x 'daorecomp\.exe' >/dev/null 2>&1
    fi
}

# An existing file or folder's absolute path as the game sees it: C:/... on Windows,
# Z:/... under Wine.
game_path() {
    p=$(realpath "$1") || return 1
    if [ -n "$DAO_WINDOWS" ]; then
        cygpath -m "$p"
    else
        printf 'Z:%s' "$p"
    fi
}

_dao_proton() {
    if [ -n "${DAO_PROTON:-}" ]; then
        echo "$DAO_PROTON"
        return
    fi
    steam=
    for d in "$HOME/.local/share/Steam" "$HOME/.steam/root" "$HOME/.steam/steam"; do
        [ -d "$d/steamapps" ] && { steam=$(readlink -f "$d"); break; }
    done
    [ -n "$steam" ] || return
    { echo "$steam"
      sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' \
          "$steam/steamapps/libraryfolders.vdf" 2>/dev/null; } | sort -u |
    while IFS= read -r lib; do
        for p in "$lib"/steamapps/common/Proton\ [0-9]*; do
            [ -f "$p/proton" ] || continue
            v=${p##*/Proton }
            [ "${v%%.*}" -ge 9 ] 2>/dev/null && printf '1 %s\t%s\n' "$v" "$p"
        done
        p="$lib/steamapps/common/Proton - Experimental"
        [ -f "$p/proton" ] && printf '0 0\t%s\n' "$p"
    done | sort -V | tail -n 1 | cut -f 2
}

# Ends the test's game under Wine: timeout ends umu-launcher, not the programs it started.
_dao_stop_wine() {
    if [ -n "${PROTONPATH:-}" ] && [ -x "$PROTONPATH/files/bin/wineserver" ]; then
        WINEPREFIX="$WINEPREFIX/pfx" "$PROTONPATH/files/bin/wineserver" -k 2>/dev/null ||
            WINEPREFIX="$WINEPREFIX" "$PROTONPATH/files/bin/wineserver" -k 2>/dev/null
    fi
    # Up to 10 s, polled every 0.5 s: TERM after 2 s, KILL after 6 s.
    i=0
    while game_running && [ $i -lt 20 ]; do
        [ $i = 4 ] && pkill -i -x 'daorecomp\.exe' 2>/dev/null
        [ $i = 12 ] && pkill -KILL -i -x 'daorecomp\.exe' 2>/dev/null
        sleep 0.5
        i=$((i + 1))
    done
    game_running && echo "WARNING: the game is still running after the test."
}

# run_exe <seconds> <exe> [args...]: runs the game for at most <seconds>, then ends it.
# On Linux, DAO_SHARE (folders separated by :) are shared into Steam's runtime container,
# which sees only the home folder otherwise.
run_exe() {
    secs=$1
    shift
    if [ -z "${DAO_SOUND:-}" ]; then export DAO_MUTE=1; else unset DAO_MUTE; fi
    if [ -n "$DAO_WINDOWS" ]; then
        timeout "$secs" "$@"
        return
    fi
    command -v umu-run >/dev/null 2>&1 || { echo "umu-run isn't installed (umu-launcher)."; return 1; }
    data=${XDG_DATA_HOME:-$HOME/.local/share}/DAORecomp
    mkdir -p "$data" || return 1
    proton=$(_dao_proton)
    if [ -n "$proton" ]; then export PROTONPATH="$proton"; else unset PROTONPATH; fi
    export WINEPREFIX="$data/prefix" GAMEID=umu-0
    export PRESSURE_VESSEL_FILESYSTEMS_RW="${DAO_SHARE:-}"
    # HDR from Proton's DXGI (off unless asked for): always on in test runs.
    export PROTON_ENABLE_HDR=1 DXVK_HDR=1
    if [ -z "${DAO_WINDOW:-}" ]; then
        command -v gamescope >/dev/null 2>&1 ||
            { echo "gamescope isn't installed: install it, or set DAO_WINDOW=1."; return 1; }
        size=${DAO_TEST_SIZE:-2560x1440}
        set -- gamescope --backend headless -W "${size%x*}" -H "${size#*x}" \
            -w "${size%x*}" -h "${size#*x}" --hdr-enabled -- umu-run "$@"
    else
        set -- umu-run "$@"
    fi
    timeout "$secs" "$@"
    status=$?
    _dao_stop_wine
    return $status
}
