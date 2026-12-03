"""Exercise Qwen's manual WS transport lifecycle against host fakes."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class QwenTtsHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        tmp = Path(cls.tmp.name)
        for name in (
            "sdkconfig.h", "psa/crypto.h", "mbedtls/base64.h",
            "esp_err.h", "esp_crt_bundle.h", "esp_heap_caps.h", "esp_random.h",
            "esp_timer.h", "esp_tls.h", "esp_log.h", "freertos/FreeRTOS.h", "freertos/queue.h",
            "freertos/task.h", "freertos/idf_additions.h", "lwip/sockets.h", "muse_proxy.h", "muse_ws_transport.h",
        ):
            path = tmp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "muse_qwen_tts_fakes.h"\n')
        (tmp / "cJSON.h").write_text(
            '#pragma once\n'
            '#include <link_fakes/cJSON.h>\n'
            'static inline cJSON *cJSON_AddObjectToObject(cJSON *root, const char *name) { '
            'cJSON *item = cJSON_CreateObject(); '
            'if (!item || !cJSON_AddItemToObject(root, name, item)) { cJSON_Delete(item); return NULL; } '
            'return item; }\n'
            'static inline const char *cJSON_GetStringValue(const cJSON *item) { '
            'return cJSON_IsString(item) ? item->valuestring : NULL; }\n')
        helper_object = tmp / "muse_ws_transport.o"
        helper_command = [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O2",
                          "-Wall", "-Wextra", "-Werror", "-I", str(tmp),
                          "-I", str(ROOT / "tests"), "-I", str(ROOT / "components/muse"), "-c",
                          str(ROOT / "components/muse/muse_ws_transport.c"),
                          "-o", str(helper_object)]
        helper_result = subprocess.run(helper_command, capture_output=True, text=True)
        if helper_result.returncode:
            raise AssertionError(helper_result.stdout + helper_result.stderr)
        binary = tmp / "qwen_tts"
        command = [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O2",
                   "-Wall", "-Wextra", "-Werror", "-pthread",
                   "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                   "-I", str(tmp), "-I", str(ROOT / "tests"),
                   "-I", str(ROOT / "tests/link_fakes"),
                   "-I", str(ROOT / "components/muse"),
                   "-I", str(ROOT / "components/muse_proxy"),
                   str(ROOT / "tests/muse_qwen_tts_harness.c"),
                   str(ROOT / "tests/link_fakes/cJSON.c"), "-o", str(binary)]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.binary = binary

        stack_binary = tmp / "qwen_tts_175c"
        stack_command = command.copy()
        stack_command[stack_command.index(str(binary))] = str(stack_binary)
        stack_command[1:1] = ["-D", "CONFIG_MUSE_BOARD_WAVESHARE_S3_175C=1"]
        stack_result = subprocess.run(stack_command, capture_output=True, text=True)
        if stack_result.returncode:
            raise AssertionError(stack_result.stdout + stack_result.stderr)
        cls.stack_binary = stack_binary

        c3_binary = tmp / "qwen_tts_c3"
        c3_command = command.copy()
        c3_command[c3_command.index(str(binary))] = str(c3_binary)
        c3_command[1:1] = ["-D", "CONFIG_MUSE_BOARD_AI_PASSPORT=1"]
        c3_result = subprocess.run(c3_command, capture_output=True, text=True)
        if c3_result.returncode:
            raise AssertionError(c3_result.stdout + c3_result.stderr)
        cls.c3_binary = c3_binary

        transport_binary = tmp / "muse_ws_transport"
        transport_command = [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O2",
                             "-Wall", "-Wextra", "-Werror", "-pthread",
                             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                             "-I", str(tmp), "-I", str(ROOT / "tests"),
                             "-I", str(ROOT / "components/muse"),
                             str(ROOT / "tests/muse_ws_transport_harness.c"),
                             "-o", str(transport_binary)]
        transport_result = subprocess.run(transport_command, capture_output=True, text=True)
        if transport_result.returncode:
            raise AssertionError(transport_result.stdout + transport_result.stderr)
        cls.transport_binary = transport_binary

    def run_case(self, case, binary=None):
        result = subprocess.run([str(binary or self.binary), case], capture_output=True,
                                text=True, timeout=15,
                                env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_175c_worker_uses_caps_stack_path(self):
        self.run_case("format", self.stack_binary)

    def test_175c_supports_cross_signed_roots_without_weak_verification(self):
        overlay = (ROOT / "devices/sdkconfig.muse-waveshare-s3-175c").read_text()
        defaults = (ROOT / "sdkconfig.defaults").read_text()
        self.assertIn("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY=y", overlay)
        self.assertIn("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN=y", defaults)
        for insecure in ("CONFIG_MBEDTLS_ALLOW_WEAK_CERTIFICATE_VERIFICATION=y",
                         "CONFIG_ESP_TLS_INSECURE=y",
                         "CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY=y",
                         "CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEPRECATED_LIST=y"):
            self.assertNotIn(insecure, defaults + overlay)

    def test_direct_upgrade_and_legacy_binary_audio(self):
        self.run_case("format")

    def test_task_failed_event_is_reported(self):
        self.run_case("failure")

    def test_upgrade_requires_websocket_accept(self):
        self.run_case("bad-accept")

    def test_stream_audio_precedes_terminal_event(self):
        self.run_case("stream")

    def test_cancel_interrupts_active_stream(self):
        self.run_case("cancel")

    def test_cancel_during_connect_allows_replacement_generation(self):
        self.run_case("cancel-connect")

    def test_stream_memory_gate_rejects_before_connect(self):
        self.run_case("memory-reject")

    def test_worker_recovers_after_psram_allocation_rejection(self):
        self.run_case("allocation-reject")

    def test_c3_zero_psram_sink_bounded_internal_and_stack_released(self):
        self.run_case("c3-sink", self.c3_binary)

    def test_c3_free_and_largest_admission_legacy_rejection_and_recovery(self):
        self.run_case("c3-memory", self.c3_binary)

    def test_c3_network_done_does_not_reorder_terminal_or_drop_queued_audio(self):
        self.run_case("c3-network-done", self.c3_binary)

    def test_c3_cancel_backpressure_is_idempotent_and_recovers(self):
        self.run_case("c3-cancel-backpressure", self.c3_binary)

    def test_c3_cancel_sink_fences_context_reuse(self):
        self.run_case("c3-cancel-sink", self.c3_binary)

    def test_c3_cancel_connect_and_queue_replacement(self):
        self.run_case("cancel-connect", self.c3_binary)

    def test_c3_aggregate_text_limit_across_frames_and_slices(self):
        self.run_case("c3-overflow", self.c3_binary)

    def test_c3_submission_timestamp_includes_queue_wait(self):
        self.run_case("c3-queued-timeout", self.c3_binary)

    def test_c3_connect_io_timeout(self):
        self.run_case("c3-connect-timeout", self.c3_binary)

    def test_c3_upgrade_io_timeout(self):
        self.run_case("c3-upgrade-timeout", self.c3_binary)

    def test_c3_read_io_timeout(self):
        self.run_case("c3-read-timeout", self.c3_binary)

    def test_c3_backpressure_io_timeout(self):
        self.run_case("c3-backpressure-timeout", self.c3_binary)

    def test_c3_allocation_failure_releases_worker_and_recovers(self):
        self.run_case("c3-allocation-recovery", self.c3_binary)

    def test_real_transport_slices_7_16_64_bit_lengths_and_empty_frames(self):
        self.run_case("large-slices", self.transport_binary)

    def test_real_transport_fragmented_messages_and_control_interleaving(self):
        self.run_case("fragmentation", self.transport_binary)

    def test_real_transport_preserves_partial_headers_and_payloads(self):
        self.run_case("partial-reads", self.transport_binary)

    def test_real_transport_rejects_noncanonical_lengths_and_frame_order(self):
        self.run_case("invalid-slices", self.transport_binary)

    def test_real_transport_partial_deadlines_cancel_eof_and_bounded_write(self):
        self.run_case("deadline-cancel", self.transport_binary)

    def test_shared_transport_masking_and_ping_pong(self):
        result = subprocess.run([str(self.transport_binary), "frames"], capture_output=True,
                                text=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_shared_transport_rejects_invalid_control_and_rsv_frames(self):
        result = subprocess.run([str(self.transport_binary), "invalid-controls"], capture_output=True,
                                text=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_shared_transport_rejects_oversized_frame(self):
        result = subprocess.run([str(self.transport_binary), "oversize"], capture_output=True,
                                text=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
