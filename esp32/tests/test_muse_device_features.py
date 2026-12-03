import ctypes
import os
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Window(ctypes.Structure):
    _fields_ = [("active", ctypes.c_bool), ("failures", ctypes.c_uint),
                ("deadline_us", ctypes.c_int64), ("pin", ctypes.c_char * 7),
                ("token", ctypes.c_char * 33), ("authenticated", ctypes.c_bool)]


class DeviceFeatureTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        lib = Path(cls.temp.name) / "features.so"
        subprocess.run([os.environ.get("CC", "cc"), "-shared", "-fPIC", "-std=c11",
                        "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "components/muse"),
                        str(ROOT / "components/muse/muse_segment.c"),
                        str(ROOT / "components/muse/muse_portal_auth.c"), "-o", str(lib)], check=True)
        cls.lib = ctypes.CDLL(str(lib))
        cls.lib.muse_segment_bytes.argtypes = [ctypes.c_char_p, ctypes.c_uint]
        cls.lib.muse_segment_bytes.restype = ctypes.c_size_t
        cls.lib.muse_portal_auth_open.argtypes = [ctypes.POINTER(Window), ctypes.c_int64, ctypes.c_char_p, ctypes.c_char_p]
        for name in ("login", "check"):
            fn = getattr(cls.lib, "muse_portal_auth_" + name)
            fn.argtypes = [ctypes.POINTER(Window), ctypes.c_int64, ctypes.c_char_p]
            fn.restype = ctypes.c_bool
        cls.lib.muse_portal_auth_active.argtypes = [ctypes.POINTER(Window), ctypes.c_int64]
        cls.lib.muse_portal_auth_active.restype = ctypes.c_bool

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_segment_round_trip_at_every_limit(self):
        original = ("你好，Muse。English words! 第二段：emoji 😀 与标点！？\n" * 23).encode()
        for limit in range(1, 71):
            remaining, chunks = original, []
            while remaining:
                n = self.lib.muse_segment_bytes(remaining, limit)
                self.assertGreater(n, 0)
                self.assertLessEqual(len(remaining[:n].decode()), limit)
                chunks.append(remaining[:n])
                remaining = remaining[n:]
            self.assertEqual(b"".join(chunks), original)

    def test_prefer_sentence_boundary(self):
        text = "第一句。第二句还没结束".encode()
        self.assertEqual(self.lib.muse_segment_bytes(text, 8), len("第一句。".encode()))

    def test_invalid_utf8(self):
        for bad in [b"\xc0\xaf", b"\xed\xa0\x80", b"\xf4\x90\x80\x80", b"\xf0\x80\x80\x80", b"\xe4\xb8", b"\xff"]:
            self.assertEqual(self.lib.muse_segment_bytes(bad, 200), 0)
        self.assertEqual(self.lib.muse_segment_bytes(b"", 200), 0)
        self.assertEqual(self.lib.muse_segment_bytes(b"hello", 0), 0)

    def test_image_drives_resolve_to_mounted_files(self):
        overlay = ROOT / "devices/sdkconfig.muse-waveshare-s3-175c"
        config = dict(line.split("=", 1) for line in overlay.read_text().splitlines()
                      if line.startswith("CONFIG_") and "=" in line)
        for backend, letter, root, filename in (
                ("POSIX", "A", "/spiffs", "boot.gif"),
                ("STDIO", "D", "/diy", "s00-0000000000000001.png")):
            self.assertEqual(config[f"CONFIG_LV_USE_FS_{backend}"], "y")
            self.assertEqual(int(config[f"CONFIG_LV_FS_{backend}_LETTER"]), ord(letter))
            prefix = json.loads(config[f"CONFIG_LV_FS_{backend}_PATH"])
            # LVGL concatenates the configured prefix and stripped drive path.
            self.assertEqual(prefix + filename, root + "/" + filename)

    def opened(self):
        state = Window()
        self.lib.muse_portal_auth_open(ctypes.byref(state), 100, b"123456", b"a" * 32)
        return state

    def test_default_closed_and_exact_expiry(self):
        state = Window()
        self.assertFalse(self.lib.muse_portal_auth_active(ctypes.byref(state), 0))
        state = self.opened()
        self.assertTrue(self.lib.muse_portal_auth_active(ctypes.byref(state), 60000099))
        self.assertFalse(self.lib.muse_portal_auth_active(ctypes.byref(state), 60000100))
        self.assertEqual(state.token, b"")

    def test_five_failures_lock_window_without_extending_it(self):
        state = self.opened()
        for i in range(5):
            self.assertFalse(self.lib.muse_portal_auth_login(ctypes.byref(state), 1000+i, b"000000"))
            if i < 4:
                self.assertTrue(state.active)
                self.assertEqual(state.deadline_us, 60000100)
        self.assertFalse(state.active)
        self.assertFalse(self.lib.muse_portal_auth_login(ctypes.byref(state), 2000, b"123456"))

    def test_session_lifetime_wrong_token_and_replay(self):
        state = self.opened()
        self.assertFalse(self.lib.muse_portal_auth_check(ctypes.byref(state), 1000, b"a" * 32))
        self.assertTrue(self.lib.muse_portal_auth_login(ctypes.byref(state), 2000, b"123456"))
        self.assertEqual(state.pin, b"")
        self.assertFalse(self.lib.muse_portal_auth_login(ctypes.byref(state), 3000, b"123456"))
        self.assertFalse(self.lib.muse_portal_auth_check(ctypes.byref(state), 4000, b"b" * 32))
        self.assertEqual(state.deadline_us, 60002000)
        self.assertTrue(self.lib.muse_portal_auth_check(ctypes.byref(state), 5000, b"a" * 32))
        self.assertEqual(state.deadline_us, 60005000)
        self.lib.muse_portal_auth_open(ctypes.byref(state), 6000, b"654321", b"b" * 32)
        self.assertFalse(self.lib.muse_portal_auth_check(ctypes.byref(state), 7000, b"a" * 32))


if __name__ == "__main__":
    unittest.main()
