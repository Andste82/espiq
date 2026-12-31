#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Puts together the web page that flashes ESPIQ in the browser.

Each firmware directory holds images named espiq-<version>-<chip>.bin that are
written to address 0, as in the releases on GitHub. Subdirectories are searched
as well.
"""

import argparse
import hashlib
import io
import json
import re
import shutil
import tarfile
import urllib.request
from pathlib import Path

ESPTOOL_URL = "https://registry.npmjs.org/esptool-js/-/esptool-js-0.8.1.tgz"
ESPTOOL_SHA512 = (
    "a6bf82aee6080568ac76b33e064986ed163aed3a2b7e9ddd5f38d4be615d6e0d"
    "5681ae67f0a907d3ad89a057ff60e3bf1b1e0c44f1d8c86e6e7a3317c12ba7ad"
)
ROOT = Path(__file__).resolve().parent.parent


def add_esptool(site: Path) -> None:
    with urllib.request.urlopen(ESPTOOL_URL, timeout=60) as response:
        package = response.read()
    if hashlib.sha512(package).hexdigest() != ESPTOOL_SHA512:
        raise SystemExit("esptool-js has an unexpected checksum")
    with tarfile.open(fileobj=io.BytesIO(package)) as archive:
        for source, target in [
            ("package/bundle.js", "esptool.js"),
            ("package/LICENSE", "esptool.LICENSE.txt"),
        ]:
            (site / target).write_bytes(archive.extractfile(source).read())


def add_versions(site: Path) -> None:
    """Gives every version of a script its own address, so browsers never mix
    a new page with old scripts from their cache."""
    # The address of esptool.js has to be in flasher.js before that gets its own.
    for script, user in [
        ("esptool.js", "flasher.js"),
        ("flasher.js", "index.html"),
    ]:
        version = hashlib.sha256((site / script).read_bytes()).hexdigest()[:12]
        text = (site / user).read_text()
        if text.count(f'{script}"') != 1:
            raise SystemExit(f"{user} has to load {script} exactly once")
        (site / user).write_text(text.replace(f'{script}"', f'{script}?v={version}"'))


def describe(image: Path) -> dict:
    """What the page has to know about an image. Flash size and PSRAM are options of the build."""
    chip = image.stem.rpartition("-")[2]
    options = (ROOT / "firmware/chips" / chip / "sdkconfig.defaults").read_text()
    data = image.read_bytes()
    return {
        # As esptool-js spells it, for example ESP32-C5
        "chip": re.sub(r"^ESP32(?=.)", "ESP32-", chip.upper()),
        "flash_mb": int(re.search(r"^CONFIG_ESPTOOLPY_FLASHSIZE_(\d+)MB=y$", options, re.M)[1]),
        "psram": "CONFIG_SPIRAM=y" in options.splitlines(),
        "file": image.name,
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }


def add_firmware(site: Path, channel: str, source: Path, name: str) -> dict:
    target = site / "firmware" / channel
    target.mkdir(parents=True)
    images = sorted(source.rglob("espiq-*.bin"), key=lambda path: path.name)
    if not images:
        raise SystemExit(f"no firmware in {source}")
    for image in images:
        shutil.copyfile(image, target / image.name)
    chips = [describe(image) for image in images]
    print(f"{channel} {name}: {', '.join(chip['chip'] for chip in chips)}")
    return {"name": name, "chips": chips}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="directory of the page, is replaced")
    for channel in ["release", "nightly"]:
        parser.add_argument(f"--{channel}", nargs=2, metavar=("DIRECTORY", "NAME"))
    options = parser.parse_args()
    if not (options.release or options.nightly):
        parser.error("give --release or --nightly")

    site = options.output
    if site.exists():
        # Only ever replaces a page of this script.
        if any(site.iterdir()) and not (site / "firmware.json").exists():
            raise SystemExit(f"{site} contains something else")
        shutil.rmtree(site)
    shutil.copytree(ROOT / "web/flasher", site)
    add_esptool(site)
    add_versions(site)
    channels = {
        channel: add_firmware(site, channel, Path(given[0]), given[1])
        for channel in ["release", "nightly"]
        if (given := getattr(options, channel))
    }
    (site / "firmware.json").write_text(json.dumps(channels, indent=1))


if __name__ == "__main__":
    main()
