"""python install.py [--iso X] [--dest Y]: the window without arguments, the command line with them
(the disc image is needed only until its game files are extracted to Y/game, so not to update)."""
import argparse
import json
import os
import re
import sys
from pathlib import Path

from . import deps, pipeline, toolchain
from .util import BUNDLED, IS_WINDOWS, PORTABLE_ROOT, VERSION, BadInput, InstallError, Reporter


def ask_license():
    print(f"Building needs the Microsoft Visual C++ runtime headers/libraries and the Windows SDK,\n"
          f"which are downloaded from Microsoft. Their license: {deps.MSVC_LICENSE_URL}")
    if not sys.stdin.isatty():
        return False
    try:
        return input("Do you accept it? (yes/no) ").strip().lower() in ("y", "yes")
    except EOFError:
        return False


def main():
    prog = "python.exe installer.pyz" if BUNDLED else "install.py"
    parser = argparse.ArgumentParser(prog=prog, description=__doc__.replace("python install.py", prog))
    parser.add_argument("--iso", help="the Dragon Age: Origins (Xbox 360) disc image (not needed to update an "
                                      "install whose game files are extracted)")
    parser.add_argument("--dest", help="install folder (game files go into its game/ folder)")
    parser.add_argument("--title-update", help="Title Update 6's or 7's package (optional: needed by Awakening and the "
                                               "DLC campaigns; kept in the install's title_update/ folder)")
    parser.add_argument("--accept-msvc-license", action="store_true",
                        help=f"accept the license of the Microsoft build tools ({deps.MSVC_LICENSE_URL})")
    parser.add_argument("--llvm", default="auto",
                        help="'auto' (default), 'download' (the pinned LLVM), or an LLVM bin directory")
    parser.add_argument("--jobs", type=int, default=0, help="parallel compile jobs (default: all cores)")
    parser.add_argument("--prepare-only", action="store_true",
                        help="set up sources, toolchain and recompiler without a disc image (checks a system)")
    parser.add_argument("--shortcuts", action="store_true",
                        help="create Start menu and desktop shortcuts (Windows; the window has a checkbox for it)")
    parser.add_argument("--gui", action="store_true", help="open the window even with other arguments")
    parser.add_argument("--update", action="store_true",
                        help="with --gui: update the install in --dest, starting at once if nothing's missing "
                             "(the launcher's Update)")
    parser.add_argument("--progress-json", action="store_true",
                        help="for the launcher: no questions, and one JSON object per output line")
    parser.add_argument("--recomplauncher-prepare", action="store_true",
                        help="for RecompLauncher (the prepare step in recomplauncher.json): no window or questions, "
                             "builds into --dest (default: the portable folder this installer is in) and prints "
                             "'progress <0..1> <text>' lines")
    parser.add_argument("--version", action="version", version=VERSION)
    args = parser.parse_args()
    if args.update and not args.gui:
        parser.error("--update goes with --gui (on the command line, --dest alone updates)")
    if args.progress_json:
        return run_for_launcher(args)
    if args.recomplauncher_prepare:
        return run_prepare(args)

    if args.gui or not (args.iso or args.dest or args.prepare_only):
        # (The bundled installer's Python has no Tkinter: the launcher is its window.)
        if BUNDLED:
            parser.print_help()
            return 2
        try:
            from . import gui
        except ImportError:
            if args.gui or IS_WINDOWS:
                raise
            print("Tkinter is not installed (Debian/Ubuntu: python3-tk); use the command line:\n")
            parser.print_help()
            return 2
        if not IS_WINDOWS and not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
            parser.print_help()
            return 2
        gui.main(args.iso or "", args.dest or "", args.update)
        return 0

    if not args.prepare_only and not args.dest:
        parser.error("--dest is needed (and --iso, unless the game files are already extracted there)")
    # Accepted on an earlier run if the CRT/SDK are already set up.
    accept = args.accept_msvc_license or toolchain.winsysroot_ready() or ask_license()
    options = pipeline.Options(iso=args.iso, dest=args.dest, title_update=args.title_update,
                               accept_license=accept, llvm=args.llvm, jobs=args.jobs, shortcuts=args.shortcuts)
    reporter = Reporter()
    try:
        if args.prepare_only:
            pipeline.prepare_only(reporter, options)
        else:
            pipeline.run_all(reporter, options)
    except KeyboardInterrupt:
        print("\nStopped. Running the installer again resumes where it stopped.")
        return 1
    except InstallError as e:
        print(f"\nError: {e}\nRunning the installer again resumes where it stopped.", file=sys.stderr)
        return 1
    return 0


def run_for_launcher(args):
    """The launcher runs the installer hidden and shows its output: one JSON object per
    line, {"status"|"log"|"error": text}, {"progress": 0..1 or null}, {"done": path}."""
    def emit(**item):
        # ASCII only, so the pipe's code page doesn't matter.
        sys.stdout.write(json.dumps(item) + "\n")
        sys.stdout.flush()

    if not args.dest:
        emit(error="No install folder given.")
        return 2
    options = pipeline.Options(iso=args.iso, dest=args.dest, title_update=args.title_update,
                               accept_license=args.accept_msvc_license or toolchain.winsysroot_ready(),
                               llvm=args.llvm, jobs=args.jobs, shortcuts=args.shortcuts)
    reporter = Reporter(log=lambda text: emit(log=text), status=lambda text: emit(status=text),
                        progress=lambda fraction: emit(progress=fraction))
    try:
        launch = pipeline.run_all(reporter, options)
    except InstallError as e:
        emit(error=str(e))
        return 1
    except Exception as e:  # shown to the player rather than lost with the hidden console
        emit(error=f"The installer failed: {type(e).__name__}: {e}")
        return 1
    emit(done=str(launch))
    return 0


# How much of the whole each of pipeline.run_all's steps is, roughly (its time on a
# first build), for one progress bar: checking, extracting, sources and tools, the
# compiler, the recompiler and recompiling, building the game, installing.
STEP_SHARES = (0.02, 0.08, 0.15, 0.10, 0.15, 0.45, 0.05)
# Written into the install when a prepare finishes (recomplauncher.json's "done"), and
# removed when one starts, so an interrupted build doesn't count as done.
PREPARED_MARKER = "recomplauncher-prepared.txt"


def run_prepare(args):
    """RecompLauncher's prepare step: builds the game into its folder, printing one line
    per change of progress, "progress <0..1> <text>", the build's output between them, and
    on failure the reason last (with "wrong-input <id> <reason>" before it when a file the
    player chose is the wrong one). No questions: the license is accepted with
    --accept-msvc-license (the launcher's tick) or on an earlier run."""
    # Its lines are read as UTF-8 whatever the console's code page.
    sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    sys.stderr.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    dest = Path(args.dest) if args.dest else PORTABLE_ROOT
    if dest is None:
        print("No install folder: give --dest, or run the installer from the portable folder.")
        return 2
    marker = dest / PREPARED_MARKER
    state = {"step": 1, "text": "Starting", "shown": -1.0}

    def show(fraction, force=False):
        step = state["step"]
        value = sum(STEP_SHARES[:step - 1]) + STEP_SHARES[step - 1] * min(max(fraction, 0.0), 1.0)
        # Never backwards (a step's second part starts again from 0); at most 1 in 200.
        value = min(max(value, state["shown"]), 1.0)
        if force or value - state["shown"] >= 0.005:
            state["shown"] = value
            print(f"progress {value:.3f} {state['text']}")

    def status(text):
        match = re.match(r"\[(\d+)/(\d+)\]\s*(.*)", text)
        if match and 1 <= int(match.group(1)) <= len(STEP_SHARES):
            state["step"], state["text"] = int(match.group(1)), match.group(3)
            show(0.0, force=True)
        else:
            log(text)

    def log(text):
        # (Not to be taken for the launcher's own lines.)
        if text.startswith(("progress ", "wrong-input ")):
            text = "  " + text
        print(text)

    options = pipeline.Options(iso=args.iso, dest=dest, title_update=args.title_update,
                               accept_license=args.accept_msvc_license or toolchain.winsysroot_ready(),
                               llvm=args.llvm, jobs=args.jobs)
    reporter = Reporter(log=log, status=status, progress=lambda fraction: show(fraction or 0.0))
    try:
        marker.unlink(missing_ok=True)
        pipeline.run_all(reporter, options)
        marker.write_text(f"{VERSION}\n", encoding="utf-8")
    except BadInput as e:
        print(f"wrong-input {'tu' if e.which == 'title_update' else 'game'} {e}")
        print(f"Error: {e}")
        return 1
    except InstallError as e:
        print(f"Error: {e}")
        return 1
    except Exception as e:  # the launcher shows the last lines: the reason goes there
        print(f"Error: the build failed: {type(e).__name__}: {e}")
        return 1
    state["text"] = "Done"
    show(1.0, force=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
