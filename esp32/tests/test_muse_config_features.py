"""Host-only feature selection smoke tests; no IDF configure/build or radios."""

import csv
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"


class MuseConfigFeatureTests(unittest.TestCase):
    def preprocess(self, filename, *, diy=0, qwen=1, passport=1):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            self.skipTest("C preprocessor unavailable")
        source = re.sub(r"^#include[^\n]*", "", (MUSE / filename).read_text(), flags=re.MULTILINE)
        args = [*cc, "-E", "-P", "-x", "c", "-", "-DCONFIG_MUSE_DEVICE_CONFIG=1",
                f"-DCONFIG_MUSE_DIY={diy}", f"-DCONFIG_MUSE_QWEN_TTS={qwen}",
                f"-DCONFIG_MUSE_BOARD_AI_PASSPORT={passport}", f"-DCONFIG_SPIRAM={int(not passport)}"]
        proc = subprocess.run(args, input=source, capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return proc.stdout

    def sources(self, *, qwen, diy, passport):
        cmake = shutil.which("cmake")
        if not cmake:
            self.skipTest("CMake unavailable")
        # Execute only the real source-selection section, not IDF registration,
        # certificates, managed-component resolution or any build command.
        source = (MUSE / "CMakeLists.txt").read_text().split("set(muse_priv_requires", 1)[0]
        source = source.replace("CONFIGURE_DEPENDS", "")  # file-watching is invalid in -P script mode
        # set_source_files_properties isn't scriptable either (the avatar pack's
        # compile definitions): only the source lists matter here.
        import re
        source = re.sub(r"set_source_files_properties\(.*?\)", "", source, flags=re.S)
        with tempfile.TemporaryDirectory(prefix="muse-features-") as tmp:
            out = Path(tmp)
            script = out / "sources.cmake"
            script.write_text(f'set(COMPONENT_DIR "{MUSE}")\n' +
                              f'set(CMAKE_CURRENT_SOURCE_DIR "{MUSE}")\n'
                              f'set(CONFIG_MUSE_ENABLED ON)\nset(CONFIG_MUSE_DEVICE_CONFIG ON)\n'
                              f"set(CONFIG_MUSE_QWEN_TTS {int(qwen)})\nset(CONFIG_MUSE_DIY {int(diy)})\n"
                              f"set(CONFIG_MUSE_HATCH {int(not passport)})\n"
                              f"set(CONFIG_MUSE_BOARD_AI_PASSPORT {int(passport)})\n"
                              f"set(CONFIG_MUSE_BOARD_WAVESHARE_S3_175C {int(not passport)})\n"
                              f'set(COMPONENT_DIR "{MUSE}")\n' + source +
                              f'\nfile(WRITE "{out / "sources.txt"}" "${{srcs}}")\n')
            proc = subprocess.run([cmake, "-P", str(script)], cwd=out, capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return set((out / "sources.txt").read_text().split(";"))

    def test_c3_base_qwen_sources_link_without_psram_diy(self):
        srcs = self.sources(qwen=True, diy=False, passport=True)
        self.assertTrue({"muse_device_config.c", "muse_locale.c", "muse_portal.c", "muse_portal_auth.c",
                         "muse_mem.c", "muse_segment.c", "muse_qwen_tts.c", "muse_ws_transport.c",
                         "muse_link_tts.c", "muse_chat_link.c"} <= srcs)
        self.assertFalse({"muse_diy.c", "muse_diy_validate.c", "muse_chat_session.cpp"} & srcs)
        for filename in ("muse_app.c", "muse_ui.c", "muse_portal.c", "muse_settings_ui.c"):
            with self.subTest(filename=filename):
                preprocessed = self.preprocess(filename)
                self.assertNotRegex(preprocessed, r"\bmuse_diy_\w+")
                self.assertNotIn("s_image_picker", preprocessed)
                if filename == "muse_portal.c":
                    self.assertNotIn("diy_finish", preprocessed)
                    self.assertIn("muse_portal_auth_check", preprocessed)
                    self.assertIn("ESP_ERR_NOT_SUPPORTED", preprocessed)

    def test_s3_retains_full_source_and_diy_paths(self):
        srcs = self.sources(qwen=True, diy=True, passport=False)
        self.assertTrue({"muse_diy.c", "muse_diy_validate.c", "muse_qwen_tts.c", "muse_chat_session.cpp"} <= srcs)
        self.assertNotIn("muse_link_tts.c", srcs)
        for filename in ("muse_app.c", "muse_ui.c", "muse_portal.c"):
            self.assertRegex(self.preprocess(filename, diy=1, passport=0), r"\bmuse_diy_\w+")

    def test_base_only_excludes_optional_features_without_changing_persisted_layout(self):
        srcs = self.sources(qwen=False, diy=False, passport=True)
        self.assertTrue({"muse_device_config.c", "muse_locale.c", "muse_portal.c"} <= srcs)
        self.assertFalse({"muse_segment.c", "muse_qwen_tts.c", "muse_diy.c", "muse_link_tts.c"} & srcs)
        self.assertIn("muse_ws_transport.c", srcs)  # C3 Noise RX also uses the nonblocking slice transport.
        settings = self.preprocess("muse_settings_ui.c", qwen=0)
        self.assertNotIn("on_tts_switch", settings)
        self.assertNotIn("s_image_picker", settings)
        self.assertIn("on_language", settings)
        self.assertIn("on_portal_switch", settings)
        # Optional features never change the disk structure: the header has no
        # config guards around persisted members, including all image mappings.
        header = (MUSE / "muse_device_config.h").read_text()
        self.assertNotRegex(header, r"#\s*if.*CONFIG_MUSE_(?:DIY|QWEN_TTS)")

    def test_passport_layout_keeps_factory_data_and_product_offsets(self):
        lines = (ROOT / "partitions_muse_ai_passport.csv").read_text().splitlines()
        partitions = {}
        for fields in csv.reader(line for line in lines if line.strip() and not line.lstrip().startswith("#")):
            name, _, _, offset, size = (field.strip() for field in fields[:5])
            start, length = int(offset, 0), int(size, 0)
            partitions[name] = (start, start + length)
        self.assertEqual(partitions["nvs"], (0x3E0000, 0x3EC000))
        self.assertEqual(partitions["ota_0"], (0x420000, 0x7E0000))
        self.assertEqual(partitions["prod_data"], (0x7E0000, 0x7E1000))
        self.assertEqual(partitions["prod_bak"], (0x7E1000, 0x7E2000))
        self.assertNotIn("ota_1", partitions)
        protected = ((0x9000, 0x10000), (0x356000, 0x35A000),
                     (0x360000, 0x3E0000), (0x3F0000, 0x420000))
        previous_end = 0
        for start, end in sorted(partitions.values()):
            self.assertGreaterEqual(start, previous_end)
            self.assertLessEqual(end, 0x800000)
            for a, b in protected:
                self.assertTrue(end <= a or start >= b)
            previous_end = end
        overlay = (ROOT / "devices/sdkconfig.muse-ai-passport").read_text()
        self.assertIn('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_muse_ai_passport.csv"', overlay)
        self.assertIn('CONFIG_PARTITION_TABLE_OFFSET=0x8000', overlay)
        self.assertIn("CONFIG_HOMEHUB_OTA_ENABLED=n", overlay)
        self.assertIn("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY=y", overlay)

    def test_kconfig_base_admits_c3_and_overlay_keeps_diy_disabled(self):
        kconfig = (MUSE / "Kconfig").read_text()
        base = kconfig.split("    config MUSE_DEVICE_CONFIG\n", 1)[1].split("    config MUSE_QWEN_TTS\n", 1)[0]
        self.assertIn("depends on MUSE_BOARD_WAVESHARE_S3_175C || MUSE_BOARD_AI_PASSPORT", base)
        self.assertNotIn("SPIRAM", base)
        self.assertNotIn("MUSE_HATCH", base)
        diy = kconfig.split("    config MUSE_DIY\n", 1)[1].split("    config MUSE_QWEN_TTS_API_KEY\n", 1)[0]
        self.assertIn("MUSE_BOARD_WAVESHARE_S3_175C && SPIRAM", diy)
        overlay = (ROOT / "devices/sdkconfig.muse-ai-passport").read_text()
        for line in ("CONFIG_MUSE_DEVICE_CONFIG=y", "CONFIG_MUSE_QWEN_TTS=y", "CONFIG_MUSE_DIY=n", "CONFIG_SPIRAM=n"):
            self.assertIn(line, overlay.splitlines())
        self.assertIn("CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384", overlay.splitlines())
        self.assertIn("CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN=1024", overlay.splitlines())
        self.assertNotIn("CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=4096", overlay)


if __name__ == "__main__":
    unittest.main()
