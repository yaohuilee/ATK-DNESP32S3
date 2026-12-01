"""Exercise the write guard without opening a serial port."""

import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from flash_partition import write_partition


class PartitionGuardTest(unittest.TestCase):
    def setUp(self):
        self.build = Path(self.enterContext(TemporaryDirectory()))
        self.table = bytes(0xC00)
        (self.build / "partition-table.bin").write_bytes(self.table)
        (self.build / "flasher_args.json").write_text(
            json.dumps({"partition-table": {"file": "partition-table.bin", "offset": "0x8000"}}),
            encoding="utf-8",
        )
        self.image = self.build / "test.bin"
        self.image.write_bytes(b"test image")
        self.enterContext(patch.dict("flash_partition.os.environ", {"IDF_PATH": str(self.build)}))
        self.enterContext(patch(
            "flash_partition.subprocess.check_output",
            return_value="radio_wifi,data,nvs,0x7e0000,24K,\n",
        ))
        self.esptool = self.enterContext(patch("flash_partition.subprocess.run"))

    def simulate_device(self, actual_table):
        def command(args, **kwargs):
            if "read_flash" in args:
                Path(args[-1]).write_bytes(actual_table)

        self.esptool.side_effect = command

    def test_mismatched_board_layout_refuses_to_write(self):
        self.simulate_device(b"\xff" * len(self.table))
        with self.assertRaisesRegex(ValueError, "Flash write refused"):
            write_partition("TEST", self.build, "radio_wifi", self.image)
        self.assertEqual(self.esptool.call_count, 1)
        self.assertIn("read_flash", self.esptool.call_args.args[0])

    def test_matching_board_writes_selected_partition(self):
        self.simulate_device(self.table)
        write_partition("TEST", self.build, "radio_wifi", self.image)
        self.assertEqual(self.esptool.call_count, 2)
        self.assertEqual(self.esptool.call_args.args[0][-3:], ["write_flash", "0x7e0000", str(self.image)])

    def test_image_larger_than_partition_is_rejected_before_accessing_board(self):
        self.image.write_bytes(bytes(0x6001))
        with self.assertRaisesRegex(ValueError, "too large"):
            write_partition("TEST", self.build, "radio_wifi", self.image)
        self.esptool.assert_not_called()


if __name__ == "__main__":
    unittest.main()
