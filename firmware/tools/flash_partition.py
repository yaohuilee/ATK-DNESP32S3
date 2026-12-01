"""Write one image after verifying the device's partition table against the build."""

import argparse
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def partition_size(value):
    multiplier = {"K": 1024, "M": 1024 * 1024}.get(value[-1])
    return int(value[:-1], 0) * multiplier if multiplier else int(value, 0)


def write_partition(port, build, name, image, *, check_only=False):
    idf_path = Path(os.environ["IDF_PATH"])
    args = json.loads((build / "flasher_args.json").read_text(encoding="utf-8"))
    table = args["partition-table"]
    offset = int(table["offset"], 0)
    local_table = build / table["file"]
    expected = local_table.read_bytes()
    if len(expected) != 0xC00:
        raise ValueError("Unexpected build partition table size")
    csv_text = subprocess.check_output(
        [sys.executable, str(idf_path / "components/partition_table/gen_esp32part.py"), str(local_table)],
        text=True,
    )
    entries = [row for row in csv.reader(csv_text.splitlines()) if len(row) >= 5 and row[0] == name]
    if len(entries) != 1:
        raise ValueError(f"Expected one partition named {name} in {local_table}")
    _, kind, subtype, address, size, *_ = entries[0]
    if name == "radio_wifi" and (kind, subtype, int(address, 0), partition_size(size)) != (
        "data", "nvs", 0x7E0000, 0x6000
    ):
        raise ValueError("Unexpected radio_wifi partition geometry")
    image_size = image.stat().st_size
    if not 0 < image_size <= partition_size(size):
        raise ValueError(f"Image is empty or too large for {name}")

    esptool = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port", port, "--baud", "460800"]
    with TemporaryDirectory(prefix="dnesp32s3-table-") as directory:
        actual_table = Path(directory) / "partition-table.bin"
        subprocess.run([*esptool, "read_flash", hex(offset), hex(len(expected)), str(actual_table)], check=True)
        if actual_table.read_bytes() != expected:
            raise ValueError(f"{port} partition table differs from {local_table}. Flash write refused.")

    if check_only:
        print(f"{port} layout matches: {name} at {address}, {partition_size(size)} bytes.")
    else:
        subprocess.run([*esptool, "write_flash", address, str(image)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--check", action="store_true", help="Read and compare without writing")
    parser.add_argument("partition")
    parser.add_argument("image", type=Path)
    args = parser.parse_args()
    if not os.environ.get("IDF_PATH"):
        parser.error("Run from an ESP-IDF terminal with IDF_PATH set.")
    try:
        write_partition(args.port, args.build_dir, args.partition, args.image, check_only=args.check)
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
