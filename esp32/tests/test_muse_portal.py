# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0.

"""Execute the real portal dispatcher, HTTP API, BLE worker and window supervisor.

Only HTTPS startup/assets are omitted. Production auth, cJSON and the portal
state machine are linked; the unchanged task loops run to fake FreeRTOS
scheduling boundaries. Platform setters assert that short state mutations hold
portal s_lock, while finish and cleanup abort run outside it.
"""

import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"


class PortalHostTests(unittest.TestCase):
    passport = False
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="muse-portal-")
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        cjson = Path(os.environ.get("CJSON_SOURCE_DIR", str(ROOT / "managed_components/espressif__cjson/cJSON")))
        if not (cjson / "cJSON.c").is_file():
            raise unittest.SkipTest("cJSON source unavailable; run the firmware build first")
        (out / "esp_err.h").write_text("""#pragma once
typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_INVALID_ARG = 0x102,
       ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM, ESP_ERR_TIMEOUT, ESP_ERR_NOT_SUPPORTED };
""")
        (out / "esp_tls.h").write_text("#pragma once\ntypedef int esp_tls_t;\ntypedef int esp_tls_cfg_t;\n")
        (out / "esp_transport.h").write_text("#pragma once\ntypedef void *esp_transport_handle_t;\n")
        source = (MUSE / "muse_portal.c").read_text()
        # No parsing/auth/synchronization logic is rewritten. Only transport
        # startup and embedded asset linker symbols are outside this harness.
        asset_start = source.index("#if CONFIG_MUSE_BOARD_AI_PASSPORT\nextern const uint8_t portal_html_start[]")
        tasks_start = source.index("static void supervise_window(", asset_start)
        source = source[:asset_start] + source[tasks_start:]
        source = re.sub(r"^#include [^\n]*", "", source, flags=re.MULTILINE)
        harness = (ROOT / "tests/muse_portal_harness.c").read_text()
        generated = out / "portal.c"
        generated.write_text(harness.replace("/* MUSE_PORTAL_PRODUCTION */", source))
        cls.binary = out / "portal"
        args = [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O1", "-g",
                "-Wall", "-Wextra", "-Werror", "-Wno-error=sign-compare", "-Wno-unused-function",
                f"-DCONFIG_MUSE_BOARD_AI_PASSPORT={int(cls.passport)}",
                f"-DCONFIG_MUSE_DIY={int(not cls.passport)}", "-DCONFIG_MUSE_QWEN_TTS=1",
                "-Wno-deprecated-declarations", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                "-pthread", "-I", str(out), "-I", str(ROOT / "tests"), "-I", str(MUSE),
                "-I", str(ROOT / "components/muse_proxy"), "-I", str(cjson),
                "-I", str(ROOT / "tests" / "ble_client_fakes"),   # a stand-in sdkconfig.h
                "-I", str(ROOT / "components/secure_random/include"), str(generated),
                str(MUSE / "muse_portal_auth.c"), str(cjson / "cJSON.c"), "-lm", "-o", str(cls.binary)]
        result = subprocess.run(args, text=True, capture_output=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, *args):
        result = subprocess.run([str(self.binary), *map(str, args)], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_physical_window_defaults_closed_and_network_cannot_open_it(self):
        self.run_case("closed")

    def test_portal_init_rolls_back_queue_and_partial_tasks(self):
        self.run_case("init_failures")

    def test_login_pin_hidden_and_authenticated_touch_extends_exactly_sixty_seconds(self):
        self.run_case("touch")

    def test_normal_operations_and_ble_fetch_extend_sixty_seconds_but_reads_do_not(self):
        self.run_case("operations_touch")

    def test_five_failed_pin_attempts_revoke_physical_window(self):
        self.run_case("pin_attempts")

    def test_http_get_and_set_responses_never_echo_key_or_password(self):
        self.run_case("secrets")

    def test_ble_response_and_fetch_bound_to_connection(self):
        self.run_case("ble_owner")

    def test_disconnect_revokes_token_and_stale_generation_job_cannot_modify_config(self):
        self.run_case("disconnect")

    def test_close_and_timeout_cleanup_abort_under_same_lock_and_restore_ble(self):
        for initial_ble in (0, 1):
            for expire in (0, 1):
                with self.subTest(initial_ble=initial_ble, expire=expire):
                    self.run_case("cleanup", initial_ble, expire)

    def test_valid_configuration_and_upload_dispatch_use_serial_lock(self):
        self.run_case("valid_parameters")

    def test_http_type_origin_and_size_guards_do_not_write(self):
        self.run_case("http_guards")

    def test_https_start_failure_closes_window_and_serially_aborts_upload(self):
        self.run_case("http_start_failure")

    def test_finish_has_an_owner_and_close_timeout_cancel_without_lock(self):
        self.run_case("finish_owner")

    def test_ble_finish_releases_reacquired_lock_before_read_touch_and_close(self):
        self.run_case("ble_finish_unlock")

    def test_finish_task_creation_failure_aborts_and_releases_owner(self):
        self.run_case("finish_task_failure")

    def test_http_short_body_does_not_write_and_surrounding_whitespace_is_valid(self):
        self.run_case("http_body_boundaries")

    def test_malformed_configuration_parameters_never_write_any_config(self):
        fields = {
            "image_sources": [None, [], [1] * 7, [1] * 9, [1] * 7 + [-1], [1] * 7 + [3], [1] * 7 + [1.5], [True] * 8],
            "extras_source": [None, False, 0, 3, 1.5, "1"],
            "chinese": [None, 1, "true", [], {}],
            "tts_enabled": [0, "false"], "triggered": [1], "diy_enabled": ["yes"],
            "segment_chars": [None, True, 19, 501, 20.5, "96", float("inf")],
            "extras": [-1, 65536, 1.5, "12", None],
            "endpoint": [None, 3, {}, "x" * 256], "model": [False, "x" * 96],
            "voice": [[], "x" * 96], "api_key": [123, None, "x" * 256],
            "actions": [None, {}, [], [-1] * 7, [-1] * 9, [0] * 7 + [16],
                        [0] * 7 + [-2], [0] * 7 + [0.5], [0] * 7 + [True], [0] * 7 + [None]],
        }
        for name, values in fields.items():
            for value in values:
                with self.subTest(name=name, value=value):
                    body = json.dumps({"op": "set", "chinese": True, name: value})
                    self.run_case("bad_parameters", body.replace("Infinity", "1e999"))

    def test_malformed_proxy_wifi_and_upload_parameters_never_dispatch(self):
        cases = [
            {"op": "proxy", "on": "true"}, {"op": "proxy", "auth": 1},
            {"op": "proxy", "host": "x" * 64}, {"op": "proxy", "password": None},
            {"op": "proxy", "username": "x" * 256},
            *({"op": "proxy", "port": value} for value in (0, 65536, 1.5, "1080", None, True)),
            {"op": "wifi", "ssid": "", "password": "secret"},
            {"op": "wifi", "ssid": "x" * 33, "password": "secret"},
            {"op": "wifi", "ssid": "valid", "password": "x" * 65},
            {"op": "wifi", "ssid": "valid", "password": 123},
            {"op": "wifi", "ssid": "valid"},
            {"op": "upload.begin", "slot": 16, "bytes": 1},
            {"op": "upload.begin", "slot": 0, "bytes": 524289},
            {"op": "upload.begin", "slot": 0, "bytes": 0},
            {"op": "upload.chunk", "offset": -1, "data": "YWJj"},
            {"op": "upload.chunk", "offset": 0, "data": "invalid base64"},
            {"op": "delete", "slot": 0.5}, {"op": "delete", "slot": "0"},
        ]
        for case in cases:
            with self.subTest(case=case):
                self.run_case("bad_parameters", json.dumps(case))

    def test_malformed_http_json_never_writes(self):
        for body in ("{", "[]", "null", '"text"', '{"op":', '{"op":"set",}', '{"op":true}'):
            with self.subTest(body=body):
                self.run_case("malformed", "raw", body)

    def test_malformed_ble_json_never_writes(self):
        for body in ("{", "[]", "null", '"text"', '{"op":', '{"op":"set",}', '{"op":true}'):
            with self.subTest(body=body):
                self.run_case("malformed_ble", "raw", body)

    def test_http_trailing_garbage_is_rejected_without_config_write(self):
        self.run_case("malformed", "trailing", "")

    def test_http_concatenated_json_is_rejected_without_config_write(self):
        self.run_case("malformed", "concatenated", "")

    def test_ble_trailing_garbage_is_rejected_without_config_write(self):
        self.run_case("malformed_ble", "trailing", "")

    def test_ble_concatenated_json_is_rejected_without_config_write(self):
        self.run_case("malformed_ble", "concatenated", "")


class PassportPortalHostTests(unittest.TestCase):
    passport = True
    setUpClass = classmethod(PortalHostTests.setUpClass.__func__)
    run_case = PortalHostTests.run_case

    def test_c3_base_qwen_capabilities_and_server_rejects_all_diy_mutations(self):
        self.run_case("c3_capabilities")

    def test_c3_busy_cloud_yields_then_exposes_full_login_window_and_restores_on_cancel(self):
        self.run_case("c3_startup_wait")

    def test_c3_keeper_releases_link_before_supervisor_stack_allocation(self):
        self.run_case("c3_bootstrap")

    def test_c3_lazy_allocation_busy_memory_and_startup_failure_rollback(self):
        self.run_case("c3_admission")

    def test_c3_close_timeout_workers_reclaimed_before_resource_reuse(self):
        # C3 creates no BLE queue; the HTTPS supervisor is started with the
        # physical window and is cleaned by the same transition.
        for expire in (0, 1):
            with self.subTest(expire=expire):
                self.run_case("c3_lifecycle", 0, expire)

    def test_c3_auth_http_and_ble_still_fail_closed(self):
        self.run_case("c3_auth_revocation")
        for case in ("touch", "http_guards", "http_body_boundaries"):
            with self.subTest(case=case):
                self.run_case(case)
        for raw in ("{", "[]", "null", '{"op":"get"}garbage'):
            self.run_case("malformed", "raw", raw)


if __name__ == "__main__":
    unittest.main()
