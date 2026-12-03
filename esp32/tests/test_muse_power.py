# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0.

"""Run the production power handlers and input loop with virtual monotonic time."""

import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, name):
    match = re.search(r"static void " + name + r"\([^)]*\)\n\{", source)
    brace = source.index("{", match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


class PowerHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        source = (ROOT / "components/muse/muse_input.c").read_text()
        board_header = (ROOT / "components/muse/muse_board.h").read_text()
        defines = "\n".join(re.findall(r"^#define MUSE_BTN_.*", board_header, re.M))
        constants = source[source.index("#define POLL_MS"):source.index("#define SERIAL_RX")]
        handlers = source[source.index("static bool update_power(void);"):
                          source.index("/* Talk button:")]
        production = constants + defines + "\n" + handlers + "\n" + function(source, "input_task")
        harness = (ROOT / "tests/muse_power_harness.c").read_text()
        harness = harness.replace("/* MUSE_POWER_PRODUCTION */", production)
        c = Path(cls.tmp.name) / "power.c"
        c.write_text(harness)
        cls.binaries = {}
        for target in (0, 1):
            binary = Path(cls.tmp.name) / f"power_{target}"
            result = subprocess.run([
                *shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O2",
                "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer", f"-DCONFIG_MUSE_BOARD_WAVESHARE_S3_175C={target}",
                str(c), "-o", str(binary),
            ], capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
            cls.binaries[target] = binary

    def run_case(self, target, case):
        result = subprocess.run([str(self.binaries[target]), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_short_press_toggle_without_double_ble(self): self.run_case(1, 0)
    def test_three_seconds_not_poll_count_or_goodbye_delay(self): self.run_case(1, 1)
    def test_sleeping_hold_and_large_uptime(self): self.run_case(1, 2)
    def test_cancelled_hold_restores_caption(self): self.run_case(1, 3)
    def test_delayed_release_observes_deadline(self): self.run_case(1, 4)
    def test_sleeping_task_checks_hold_every_ten_ms(self): self.run_case(1, 5)
    def test_latched_press_and_release_order(self): self.run_case(1, 6)
    def test_released_power_still_allows_long_sleep(self): self.run_case(1, 7)
    def test_external_shutdown_keeps_goodbye(self): self.run_case(1, 8)
    def test_other_touch_boards_keep_double_ble(self): self.run_case(0, 0)
    def test_other_boards_keep_hold_and_goodbye(self): self.run_case(0, 1)
    def test_other_no_touch_boards_keep_menu(self): self.run_case(0, 2)
    def test_other_boards_keep_wait_buttons(self): self.run_case(0, 3)

    def test_target_wiring_is_pwr_aux_and_boot_talk(self):
        source = (ROOT / "components/muse/boards/board_waveshare_s3_175c.c").read_text()
        self.assertIn("muse_gpio_button_poll(&s_boot) | muse_gpio_button_poll(&s_pwr) << 2", source)
        self.assertIn('.aux_button = "pwr"', source)
        self.assertIn('.talk_button = "boot"', source)

    def test_axp_hardware_fallback_stays_ten_seconds(self):
        source = (ROOT / "components/muse/muse_pmu.c").read_text()
        self.assertRegex(source, r"#define PKEY_OFF_10S\s+\(3u << 2\)")
        self.assertIn("(v & ~0x0C) | PKEY_OFF_10S", source)


if __name__ == "__main__":
    unittest.main()
