#!/usr/bin/env python3
"""Build CHIM Injury Framework release files.

Outputs (in dist/):
  chim_injury_framework-<version>.dwpkg   server package (schema 4) that CHIM installs automatically
  chim_injury_framework.tar.gz  server archive for the Server Plugins "Update" button (legacy manifest channel)
  chim-plugin.tar.gz          server files at the archive root, for CHIM Plugin Manager (GitHub topic chim-plugin)
  CHIM-Injury-Framework-<version>.zip  MO2/Vortex mod archive (DLL + INI + textures if present + embedded .dwpkg)

Optional, only with --chim-dll (the CHIM build from chim4/SkyrimPlugin):
  CHIM-Injury-Framework-CHIM-<version>.zip  mod archive for CHIM (DLL + chim4 INI + textures + CHIM/Plugins/chim-injury-framework/)

Usage:
  python scripts/build_packages.py [--dll path/to/CHIMInjury.dll] [--chim-dll path/to/chim4/CHIMInjury.dll] [--check-only]

Without --dll only the server files are built (useful for testing the server side).
"""
from __future__ import annotations

import argparse
import os
import time
import hashlib
import io
import json
import re
import sys
import tarfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DIST = ROOT / "dist"
PLUGIN_NAME = "chim_injury_framework"
# File times inside the archives. CHIM installs the package with the NEWEST file time, so every release
# must be newer than the last one. CI sets SOURCE_DATE_EPOCH to the release commit time (reproducible);
# local builds fall back to now.
BUILD_TIME = int(os.environ.get("SOURCE_DATE_EPOCH") or time.time())
TEXTURES = ROOT / "Textures"  # optional: actors/character/CHIMInjury/{Female,Male}/*.dds

# Files that make up the server extension (installed into HerikaServer/ext/chim_injury_framework/).
SERVER_FILES = ["manifest.json", "README.md", "AGENTS.md", "LICENSE", "CHANGELOG.md", "index.php", "prerequest.php", "context_pre.php"]
SERVER_DIRS = ["api", "lib", "migrations", "images"]
HOOK_NAMES = {
    "globals.php", "preprocessing.php", "prerequest.php", "context_pre.php", "context.php",
    "context_building.php", "prompts.php", "dialogue_prompt.php", "json_response_custom.php",
    "prepostrequest.php", "postrequest.php", "functions.php",
}


def read_versions() -> dict[str, str]:
    versions = {
        "manifest.json": json.loads((ROOT / "manifest.json").read_text(encoding="utf-8"))["version"],
        "dwemer-package.json": json.loads((ROOT / "dwemer-package.json").read_text(encoding="utf-8"))["version"],
    }
    cmake = (ROOT / "SkyrimPlugin" / "CMakeLists.txt").read_text(encoding="utf-8")
    versions["SkyrimPlugin/CMakeLists.txt"] = re.search(r"project\(\s*\w+\s+VERSION\s+([0-9.]+)", cmake).group(1)
    versions["SkyrimPlugin/vcpkg.json"] = json.loads((ROOT / "SkyrimPlugin" / "vcpkg.json").read_text(encoding="utf-8"))["version-string"]
    lib = (ROOT / "lib" / "chim_injury.php").read_text(encoding="utf-8")
    versions["lib/chim_injury.php"] = re.search(r"define\('CHIM_INJURY_VERSION',\s*'([^']+)'\)", lib).group(1)
    main = (ROOT / "SkyrimPlugin" / "src" / "main.cpp").read_text(encoding="utf-8")
    versions["SkyrimPlugin/src/main.cpp"] = re.search(r'kPluginVersion = "([^"]+)"', main).group(1)
    return versions


def server_payload() -> list[tuple[str, bytes]]:
    files: list[tuple[str, bytes]] = []
    for name in SERVER_FILES:
        files.append((name, (ROOT / name).read_bytes()))
    for directory in SERVER_DIRS:
        for path in sorted((ROOT / directory).rglob("*")):
            if path.is_file() and path.name != "Thumbs.db":
                rel = path.relative_to(ROOT).as_posix()
                if path.name in HOOK_NAMES:
                    sys.exit(f"error: {rel} has a HerikaServer hook name and would be loaded as a hook")
                files.append((rel, path.read_bytes()))
    return files


def texture_files() -> list[tuple[str, bytes]]:
    """Overlay textures (Textures/actors/character/CHIMInjury/...) as textures/... in the mod archive."""
    if not TEXTURES.is_dir():
        return []
    files = []
    for path in sorted(TEXTURES.rglob("*.dds")):
        files.append(("textures/" + path.relative_to(TEXTURES).as_posix(), path.read_bytes()))
    return files


def zip_bytes(entries: list[tuple[str, bytes]]) -> bytes:
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for name, data in entries:
            info = zipfile.ZipInfo(name, date_time=time.gmtime(BUILD_TIME)[:6])
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            archive.writestr(info, data)
    return buffer.getvalue()


def build_dwpkg(version: str) -> bytes:
    manifest = json.loads((ROOT / "dwemer-package.json").read_text(encoding="utf-8"))
    manifest["version"] = version
    entries = [("manifest.json", (json.dumps(manifest, indent=2) + "\n").encode("utf-8"))]
    entries += [(f"server/{name}", data) for name, data in server_payload()]
    checksums = "".join(f"{hashlib.sha256(data).hexdigest()}  {name}\n" for name, data in entries)
    entries.append(("checksums.sha256", checksums.encode("utf-8")))
    return zip_bytes(entries)


def build_server_tar(prefix: str = f"{PLUGIN_NAME}/") -> bytes:
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as archive:
        for name, data in server_payload():
            info = tarfile.TarInfo(f"{prefix}{name}")
            info.size = len(data)
            info.mode = 0o644
            info.mtime = BUILD_TIME
            archive.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


CHIM4 = ROOT / "chim4"
CHIM4_PLUGIN = CHIM4 / "CHIM" / "Plugins" / "chim-injury-framework"


def read_chim4_versions() -> dict[str, str]:
    """Version numbers of the CHIM build (chim4/), which must match the CHIM (Legacy) release number."""
    cmake = (CHIM4 / "SkyrimPlugin" / "CMakeLists.txt").read_text(encoding="utf-8")
    main = (CHIM4 / "SkyrimPlugin" / "src" / "main.cpp").read_text(encoding="utf-8")
    return {
        "chim4/CHIM/Plugins/chim-injury-framework/plugin.json": json.loads((CHIM4_PLUGIN / "plugin.json").read_text(encoding="utf-8"))["version"],
        "chim4/SkyrimPlugin/CMakeLists.txt": re.search(r"project\(\s*\w+\s+VERSION\s+([0-9.]+)", cmake).group(1),
        "chim4/SkyrimPlugin/vcpkg.json": json.loads((CHIM4 / "SkyrimPlugin" / "vcpkg.json").read_text(encoding="utf-8"))["version-string"],
        "chim4/SkyrimPlugin/src/main.cpp": re.search(r'kPluginVersion = "([^"]+)"', main).group(1),
    }


def chim4_plugin_files() -> list[tuple[str, bytes]]:
    """The CHIM server half as CHIM/Plugins/chim-injury-framework/... (CHIM uploads it from the game folder)."""
    files = []
    for path in sorted(CHIM4_PLUGIN.rglob("*")):
        rel = path.relative_to(CHIM4_PLUGIN)
        # CHIM skips paths with a segment that starts with "." and a root checksums.sha256.
        if path.is_file() and path.name != "Thumbs.db" and not any(p.startswith(".") for p in rel.parts) and rel.as_posix() != "checksums.sha256":
            files.append((f"CHIM/Plugins/chim-injury-framework/{rel.as_posix()}", path.read_bytes()))
    return files


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--dll", type=Path, help="Built CHIMInjury.dll")
    parser.add_argument("--chim-dll", type=Path, help="CHIMInjury.dll built from chim4/SkyrimPlugin (adds the CHIM zip)")
    parser.add_argument("--check-only", action="store_true")
    args = parser.parse_args()

    versions = read_versions()
    unique = set(versions.values())
    if len(unique) != 1:
        for where, value in versions.items():
            print(f"  {where}: {value}")
        sys.exit("error: version numbers differ")
    version = unique.pop()
    print(f"CHIM Injury Framework {version}")
    if args.check_only:
        server_payload()
        return 0

    DIST.mkdir(exist_ok=True)
    dwpkg = build_dwpkg(version)
    (DIST / f"{PLUGIN_NAME}-{version}.dwpkg").write_bytes(dwpkg)
    (DIST / f"{PLUGIN_NAME}.tar.gz").write_bytes(build_server_tar())
    (DIST / "chim-plugin.tar.gz").write_bytes(build_server_tar(prefix=""))  # CHIM Plugin Manager: files at the root
    print(f"  dist/{PLUGIN_NAME}-{version}.dwpkg")
    print(f"  dist/{PLUGIN_NAME}.tar.gz")
    print("  dist/chim-plugin.tar.gz")

    if args.dll:
        if not args.dll.is_file():
            sys.exit(f"error: {args.dll} not found")
        ini = ROOT / "SkyrimPlugin" / "package" / "SKSE" / "Plugins" / "CHIMInjury.ini"
        mod = [
            ("SKSE/Plugins/CHIMInjury.dll", args.dll.read_bytes()),
            ("SKSE/Plugins/CHIMInjury.ini", ini.read_bytes()),
            (f"CHIM/server-plugins/{PLUGIN_NAME}/{version}.dwpkg", dwpkg),
        ]
        textures = texture_files()
        mod += textures
        print(f"  {len(textures)} texture(s)" if textures else "  no Textures/ folder: wounds will not be drawn without a texture pack")
        archive = zip_bytes(mod)
        for name in (f"CHIM-Injury-Framework-{version}.zip", "CHIM-Injury-Framework.zip"):  # versioned + stable "latest" name
            (DIST / name).write_bytes(archive)
            print(f"  dist/{name}")

    if args.chim_dll:
        if not args.chim_dll.is_file():
            sys.exit(f"error: {args.chim_dll} not found")
        chim4_versions = read_chim4_versions()
        if set(chim4_versions.values()) != {version}:
            for where, value in chim4_versions.items():
                print(f"  {where}: {value}")
            sys.exit(f"error: chim4 version numbers differ from {version}")
        ini = CHIM4 / "SkyrimPlugin" / "package" / "SKSE" / "Plugins" / "CHIMInjury.ini"
        mod = [
            ("SKSE/Plugins/CHIMInjury.dll", args.chim_dll.read_bytes()),
            ("SKSE/Plugins/CHIMInjury.ini", ini.read_bytes()),
        ] + texture_files() + chim4_plugin_files()
        archive = zip_bytes(mod)
        for name in (f"CHIM-Injury-Framework-CHIM-{version}.zip", "CHIM-Injury-Framework-CHIM.zip"):
            (DIST / name).write_bytes(archive)
            print(f"  dist/{name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
