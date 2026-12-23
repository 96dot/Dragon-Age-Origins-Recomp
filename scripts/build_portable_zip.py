"""Builds dist/DAORecomp-Windows-x64.zip, the portable release for RecompLauncher (and for
anyone who'd rather not use an installer): recomplauncher.json at the top and the
installer (dist/installer-engine/, built first by build_installer_engine.py, or by
build_setup_exe.py) in its installer/ folder. Unpacked, it builds the game in its own
folder, keeping the build's tools there too:

    installer\\python.exe installer\\installer.pyz --recomplauncher-prepare --accept-msvc-license --iso=<game.iso>

Run from a git checkout on Windows or Linux:
    python scripts/build_portable_zip.py [--skip-installer]
"""
import sys
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO))
sys.path.insert(0, str(REPO / "scripts"))

import build_installer_engine  # noqa: E402
from installer.util import MANIFEST_NAME  # noqa: E402

OUT = REPO / "dist" / "DAORecomp-Windows-x64.zip"
# The folder of the zip the installer goes in: installer/util.py's PORTABLE_ROOT looks for
# this name, and recomplauncher.json's prepare step runs from it (change them together).
ENGINE_FOLDER = "installer"

README = """Dragon Age: Origins Recompiled, portable (Windows)

This folder builds the game from your own Xbox 360 disc image, into this folder.
RecompLauncher does it for you. Without it, open a command prompt here and run:

    installer\\python.exe installer\\installer.pyz --recomplauncher-prepare --accept-msvc-license --iso=<your game.iso>

(--accept-msvc-license accepts the license of Microsoft's C++ build tools, downloaded
from Microsoft for the build: https://go.microsoft.com/fwlink/?LinkId=2086102)
Then start DAORecomp.exe. The build's tools and files stay in recompdata\\cache\\build
(about 14 GB); the game files from the disc go into game\\.

Most players use DAORecomp.exe from the release page instead, which installs the game with
a window: https://github.com/96dot/Dragon-Age-Origins-Recomp/releases
"""


def main():
    if "--skip-installer" not in sys.argv:
        build_installer_engine.main()
    engine = build_installer_engine.OUT
    if not (engine / "python.exe").is_file() or not (engine / build_installer_engine.BUNDLE_NAME).is_file():
        sys.exit(f"{engine} isn't built.")
    OUT.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(OUT, "w") as z:
        build_installer_engine.add(z, MANIFEST_NAME, (REPO / MANIFEST_NAME).read_bytes())
        build_installer_engine.add(z, "README-portable.txt", README.replace("\n", "\r\n"))
        for path in sorted(engine.iterdir()):
            if not path.is_file():
                sys.exit(f"{path}: the installer's folder takes only files")
            build_installer_engine.add(z, f"{ENGINE_FOLDER}/{path.name}", path.read_bytes())
    print(f"built {OUT} ({OUT.stat().st_size / 2**20:.1f} MB)")


if __name__ == "__main__":
    main()
