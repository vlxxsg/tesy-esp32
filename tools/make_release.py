"""Build the release files for the web installer (ESP Web Tools) from a PlatformIO build.

  python tools/make_release.py --build .pio/build/esp32c3 --out site/firmware --version 1.0.0

Writes:
  tesy-esp32-<version>.factory.bin  merged image for a new install (offset 0, erases settings)
  tesy-esp32-<version>.ota.bin      the application only, for Wi-Fi (OTA) updates
  manifest.json                     ESP Web Tools manifest
Needs esptool >= 5 (pip install esptool).
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

NAME = "tesy-esp32"
FUNDING = "https://github.com/sponsors/vlxxsg"


def boot_app0():
    core = Path(os.environ.get("PLATFORMIO_CORE_DIR", Path.home() / ".platformio"))
    p = (
        core
        / "packages"
        / "framework-arduinoespressif32"
        / "tools"
        / "partitions"
        / "boot_app0.bin"
    )
    if not p.is_file():
        sys.exit(f"boot_app0.bin not found at {p} (run a PlatformIO build first)")
    return p


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--build", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--version", required=True)
    a = ap.parse_args()

    parts = {
        name: a.build / name
        for name in ("firmware.bin", "bootloader.bin", "partitions.bin")
    }
    for name, p in parts.items():
        if not p.is_file():
            sys.exit(f"{name} not found in {a.build} (run: pio run -e esp32c3)")
    a.out.mkdir(parents=True, exist_ok=True)
    factory = a.out / f"{NAME}-{a.version}.factory.bin"
    subprocess.run(
        [
            sys.executable,
            "-m",
            "esptool",
            "--chip",
            "esp32c3",
            "merge-bin",
            "-o",
            str(factory),
            "--flash-mode",
            "dio",
            "--flash-freq",
            "80m",
            "--flash-size",
            "4MB",
            "0x0",
            str(parts["bootloader.bin"]),
            "0x8000",
            str(parts["partitions.bin"]),
            "0xe000",
            str(boot_app0()),
            "0x10000",
            str(parts["firmware.bin"]),
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    shutil.copyfile(parts["firmware.bin"], a.out / f"{NAME}-{a.version}.ota.bin")
    manifest = {
        "name": NAME,
        "version": a.version,
        "funding_url": FUNDING,
        "new_install_prompt_erase": True,
        "new_install_improv_wait_time": 0,
        "builds": [
            {"chipFamily": "ESP32-C3", "parts": [{"path": factory.name, "offset": 0}]}
        ],
    }
    (a.out / "manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )
    print(
        f"wrote {factory.name}, {NAME}-{a.version}.ota.bin and manifest.json to {a.out}"
    )


if __name__ == "__main__":
    main()
