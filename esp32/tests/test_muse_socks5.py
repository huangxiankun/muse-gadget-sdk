# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0.

"""Compile the pure authenticator and complete proxy against deterministic fakes."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Socks5HostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        tmp = Path(cls.tmp.name)
        for name in ("esp_tls.h", "esp_transport.h", "esp_crt_bundle.h", "esp_log.h",
                     "nvs.h", "lwip/netdb.h", "lwip/sockets.h"):
            header = tmp / name
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text('#include "muse_socks5_fakes.h"\n')
        cls.binaries = {}
        for harness in ("auth", "proxy"):
            binary = tmp / harness
            command = [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O2",
                       "-Wall", "-Wextra", "-Werror", "-pthread",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                       "-include", str(ROOT / "tests/host_compat.h"),
                       "-I", str(tmp), "-I", str(ROOT / "tests"),
                       "-I", str(ROOT / "components/muse_proxy"),
                       str(ROOT / f"tests/muse_socks5_{harness}_harness.c"),
                       str(ROOT / "components/muse_proxy/muse_socks5.c"), "-o", str(binary)]
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
            cls.binaries[harness] = binary

    def run_case(self, harness, case):
        result = subprocess.run([str(self.binaries[harness]), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_auth_wire_format(self): self.run_case("auth", 0)
    def test_no_auth_ignores_credentials(self): self.run_case("auth", 1)
    def test_auth_never_downgrades_or_retries(self): self.run_case("auth", 2)
    def test_no_auth_rejects_other_methods(self): self.run_case("auth", 3)
    def test_protocol_versions(self): self.run_case("auth", 4)
    def test_every_auth_failure_status(self): self.run_case("auth", 5)
    def test_auth_io_failures_and_truncation(self): self.run_case("auth", 6)
    def test_maximum_255_byte_credentials(self): self.run_case("auth", 7)
    def test_invalid_credentials_before_io(self): self.run_case("auth", 8)
    def test_null_callbacks(self): self.run_case("auth", 9)
    def test_sensitive_clear_in_optimized_build(self): self.run_case("auth", 10)
    def test_blob_load_has_priority(self): self.run_case("proxy", 0)
    def test_legacy_load_and_migration(self): self.run_case("proxy", 1)
    def test_legacy_setters_persist_full_config(self): self.run_case("proxy", 2)
    def test_nvs_errors_do_not_publish_changes(self): self.run_case("proxy", 3)
    def test_config_validation(self): self.run_case("proxy", 4)
    def test_socks_connection_uses_one_snapshot(self): self.run_case("proxy", 5)
    def test_tls_connection_uses_one_snapshot(self): self.run_case("proxy", 6)
    def test_plain_transport_uses_one_snapshot(self): self.run_case("proxy", 7)
    def test_auth_failure_never_connects_or_falls_back(self): self.run_case("proxy", 8)
    def test_connection_failures_clear_snapshot_and_close_socket(self): self.run_case("proxy", 9)
    def test_corrupt_blob_does_not_restore_legacy_no_auth(self): self.run_case("proxy", 10)
    def test_disabled_proxy_direct_tls_and_explicit_socks(self): self.run_case("proxy", 11)
    def test_no_auth_connection_still_works(self): self.run_case("proxy", 12)
    def test_saved_strings_do_not_retain_secret_tails(self): self.run_case("proxy", 13)
    def test_connect_reply_bounds_and_reserved_byte(self): self.run_case("proxy", 14)

    def test_menu_toggle_preserves_web_config_and_reports_storage_errors(self): self.run_case("proxy", 15)

    def test_component_builds_pure_auth_module(self):
        cmake = (ROOT / "components/muse_proxy/CMakeLists.txt").read_text()
        self.assertIn('"muse_socks5.c"', cmake)

    def test_auth_packet_is_cleared_after_failed_io_too(self):
        source = (ROOT / "components/muse_proxy/muse_socks5.c").read_text()
        packet = source[source.index("uint8_t req[513]"):]
        self.assertEqual(packet.count("return "), 1)
        self.assertLess(packet.index("muse_socks5_clear(req, sizeof(req))"), packet.index("return ok"))


if __name__ == "__main__":
    unittest.main()
