#!/bin/sh
# Runs the game unattended in a background window against a sandbox: a folder with a
# `game` folder (a junction to the real one is enough) and its own `userdata` (a copy of a
# player's settings and saves). Saves can be overwritten there without touching anyone's
# real ones, and settings aren't put back afterwards (the sandbox is disposable).
#
# Usage: scripts/test/run_sandbox.sh <out dir> <seconds> <input script>
#   <input script>: a file (see scripts/test/inputs/) or inline statements.
# Environment:
#   DAO_SANDBOX=<folder>  the sandbox (required)
#   EXTRA="DAO_X=1 ..."   more variables for the game (DAO_GPU_TIMING=1, ...)
#   CAPTURE=<s>           capture interval (default 2; 0 = none)
#   EXE=<path>            the executable (default build/DAORecomp/DAORecomp.exe, else the
#                         installer's build/installer/release/DAORecomp/DAORecomp.exe)
#   DAO_PROTON=<folder>   Linux: the Proton to run it with (see platform.sh)
#
# Leaves <out dir> with capture_N.png, dao.log and xenia.log (and the logs the run wrote
# in the exe's folder), and prints a summary.
# Delete a sandbox's `game` junction with rmdir, never rm -r (that empties the target);
# on Linux, `game` is a symlink: remove it with rm, without -r or a trailing slash.
set -u
cd "$(dirname "$0")/../.." || exit 1
. scripts/test/platform.sh
if [ $# -lt 3 ]; then sed -n '7,15p' "$0"; exit 2; fi
OUT=$1; SECS=$2; INPUT=$3
SBX=${DAO_SANDBOX:-}
EXE=${EXE:-$(default_exe)}
[ -n "$SBX" ] || { echo "Set DAO_SANDBOX to the sandbox folder."; exit 1; }
[ -f "$SBX/game/default.xex" ] || { echo "No $SBX/game/default.xex."; exit 1; }
[ -d "$SBX/userdata" ] || { echo "No $SBX/userdata."; exit 1; }
[ -f "$EXE" ] || { echo "No $EXE."; exit 1; }
if game_running; then
    echo "The game is running: not starting a test."; exit 1
fi

rm -f "$SBX"/userdata/capture_*.png
CAPTURE=${CAPTURE:-2}
CAPTURE_VAR=
[ "$CAPTURE" != 0 ] && CAPTURE_VAR="DAO_CAPTURE_EVERY=$CAPTURE"
# Started in the exe's folder, as a shortcut starts it: files written to the working
# folder (mods' logs, such as OptiScaler's) land there. So the paths the game gets are
# absolute, and Windows paths (C:/..., or Z:/... under Wine). Under Wine the exe is
# started by its Linux path, and the sandbox and the real game folder its `game` links
# to are shared into Steam's runtime container.
SBX_LINUX=$(realpath "$SBX")
EXE_LINUX=$(realpath "$EXE")
SBX=$(game_path "$SBX")
[ -f "$INPUT" ] && INPUT=$(game_path "$INPUT")
if [ -n "$DAO_WINDOWS" ]; then EXE=$(game_path "$EXE"); else EXE=$EXE_LINUX; fi
[ -n "$EXE" ] && [ -n "$SBX" ] || { echo "Can't make the paths absolute."; exit 1; }
EXE_DIR=$(dirname "$EXE_LINUX")
SHARE="$SBX_LINUX:$(realpath "$SBX_LINUX/game"):$EXE_DIR:$(pwd)"
STARTED=$(mktemp) || exit 1
trap 'rm -f "$STARTED"' EXIT
# EXTRA is split into words on purpose (several VAR=value assignments).
# shellcheck disable=SC2086
(cd "$EXE_DIR" || exit 1
    export DAO_BACKGROUND=1 DAO_INPUT_SCRIPT="$INPUT" DAO_GAME="$SBX/game" DAO_SHARE="$SHARE"
    for v in $CAPTURE_VAR ${EXTRA:-}; do export "$v"; done
    run_exe "$SECS" "$EXE" --play > /dev/null 2>&1)

mkdir -p "$OUT" || exit 1
rm -f "$OUT"/capture_*.png "$OUT"/dao.log "$OUT"/xenia.log
mv "$SBX_LINUX"/userdata/capture_*.png "$OUT"/ 2>/dev/null
cp "$SBX_LINUX"/userdata/dao.log "$SBX_LINUX"/userdata/xenia.log "$OUT"/ 2>/dev/null
# Logs the run wrote in the exe's folder (mods').
find "$EXE_DIR" -maxdepth 1 -name '*.log' -newer "$STARTED" -exec cp {} "$OUT"/ \;
echo "$(ls "$OUT" | grep -c '^capture_') captures in $OUT"
grep -hiE "abort|device (removed|hung|lost)|887A000|fatal" "$OUT"/dao.log "$OUT"/xenia.log 2>/dev/null | head -5
