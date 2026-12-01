"""Write local Wi-Fi credentials to the radio_wifi partition of this firmware."""

import argparse
import csv
from getpass import getpass
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="Serial port of this board")
    args = parser.parse_args()

    idf_path = os.environ.get("IDF_PATH")
    if not idf_path:
        parser.error("Run from an ESP-IDF terminal with IDF_PATH set.")
    if not Path("build/flasher_args.json").is_file():
        parser.error("Run idf.py build from the project root first.")

    ssid = input("2.4 GHz Wi-Fi SSID: ")
    password = getpass("Wi-Fi password: ")
    if not 1 <= len(ssid.encode("utf-8")) <= 32 or not 8 <= len(password.encode("utf-8")) <= 63:
        parser.error("Expected an SSID of 1–32 bytes and a WPA passphrase of 8–63 bytes.")
    if any(char in ssid or char in password for char in "\x00\r\n"):
        parser.error("SSID and password cannot contain NUL or line breaks.")

    generator = Path(idf_path) / "components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py"
    with TemporaryDirectory(prefix="dnesp32s3-wifi-") as directory:
        credentials = Path(directory) / "wifi.csv"
        image = Path(directory) / "wifi.bin"
        with credentials.open("w", encoding="utf-8", newline="") as stream:
            csv.writer(stream).writerows([
                ("key", "type", "encoding", "value"),
                ("radio", "namespace", "", ""),
                ("ssid", "data", "string", ssid),
                ("pass", "data", "string", password),
            ])
        subprocess.run(
            [sys.executable, str(generator), "generate", str(credentials), str(image), "0x6000"],
            check=True,
        )
        credentials.unlink()
        flash_script = Path(__file__).resolve().parents[2] / "tools" / "flash_partition.py"
        subprocess.run([sys.executable, str(flash_script), "--port", args.port, "radio_wifi", str(image)], check=True)


if __name__ == "__main__":
    main()
