# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0.

"""Compile the real DIY store/parser with bounded inflater and flash/LVGL fakes."""

import binascii
import hashlib
import io
import json
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]
OK, FAIL, ARG, SIZE, STATE, NOMEM, NOTFOUND, CRC, RESPONSE = range(9)


def chunk(kind, data=b""):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", binascii.crc32(kind + data))


def png(w=2, h=2, *, depth=8, color=6, interlace=0, raw=None, before=b"", after=b"", compressed=None):
    if raw is None:
        channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}.get(color, 1)
        raw = (b"\0" + bytes((w * channels * depth + 7) // 8)) * h
    header = struct.pack(">IIBBBBB", w, h, depth, color, 0, 0, interlace)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + before +
            chunk(b"IDAT", zlib.compress(raw) if compressed is None else compressed) + after + chunk(b"IEND"))


def gif(w=1, h=1, *, frames=1, rect=None, indices=None, control=b"", min_code=2):
    fw, fh = (rect[2], rect[3]) if rect else (w, h)
    indices = [0] * (fw * fh) if indices is None else indices
    # Repeated clears keep these deliberately simple fixtures at 3-bit codes.
    codes = [4]
    for index in indices:
        codes.extend((index, 4))
    codes.append(5)
    packed = sum(code << (3 * i) for i, code in enumerate(codes)).to_bytes((len(codes) * 3 + 7) // 8, "little")
    blocks = b"".join(bytes([len(packed[i:i + 255])]) + packed[i:i + 255] for i in range(0, len(packed), 255)) + b"\0"
    descriptor = b"," + struct.pack("<HHHHB", *(rect or (0, 0, w, h)), 0)
    return (b"GIF89a" + struct.pack("<HHBBB", w, h, 0x80, 0, 0) + b"\0\0\0\xff\xff\xff" +
            (control + descriptor + bytes([min_code]) + blocks) * frames + b";")


class DIYHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="muse-diy-")
        cls.addClassCleanup(cls.temp.cleanup)
        cls.work = Path(cls.temp.name)
        cls.store = cls.work / "store"
        fake = cls.work / "include"
        for name in ("esp_err.h", "esp_heap_caps.h", "esp_log.h", "esp_partition.h", "esp_random.h", "esp_spiffs.h",
                     "freertos/FreeRTOS.h", "freertos/semphr.h", "miniz.h", "psa/crypto.h"):
            path = fake / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n")
        cls.binary = cls.work / "diy"
        args = [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O1", "-g",
                "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-pthread",
                f'-DMUSE_DIY_ROOT="{cls.store}"', "-I", str(fake), "-I", str(ROOT / "components/muse"),
                str(ROOT / "tests/muse_diy_harness.c"), str(ROOT / "components/muse/muse_diy_validate.c"),
                "-lz", "-o", str(cls.binary)]
        if sys.platform != "darwin":
            args.append("-lcrypto")
        result = subprocess.run(args, capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def setUp(self):
        if self.store.exists():
            shutil.rmtree(self.store)
        self.store.mkdir()
        self.counter = 0
        self.image = self.fixture(png())
        self.hash = hashlib.sha256(self.image.read_bytes()).hexdigest()

    def fixture(self, data):
        self.counter += 1
        path = self.work / f"fixture-{self.counter}.bin"
        path.write_bytes(data)
        return path

    def run_commands(self, *commands):
        result = subprocess.run([str(self.binary)], input="\n".join(commands) + "\n",
                                capture_output=True, text=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return [json.loads(line) for line in result.stdout.splitlines()]

    def upload(self, slot=0, path=None, digest=None):
        return f"upload {slot} {path or self.image} {digest or self.hash}"

    def validate(self, data):
        return self.run_commands(f"validate {self.fixture(data)}")[0]

    def test_mount_blank_only_after_full_scan_and_then_upload(self):
        r = self.run_commands("mount_error 1", "init", "mount_stats", self.upload(), "present 0")
        self.assertEqual(r[1]["err"], OK)
        self.assertEqual(r[2], {"formats": 1, "reads": 8192})
        self.assertEqual(r[3]["err"], OK)
        self.assertTrue(r[4]["present"])

    def test_mount_never_formats_used_unreadable_missing_or_other_errors(self):
        for mode, error, reads in ((1, FAIL, 8192), (2, FAIL, 1), (3, FAIL, 0), (0, NOMEM, 0)):
            with self.subTest(mode=mode, error=error):
                r = self.run_commands(f"partition {mode}", f"mount_error {error}", "init", "mount_stats")
                self.assertEqual(r[2]["err"], error)
                self.assertEqual(r[3], {"formats": 0, "reads": reads})
        r = self.run_commands("init", "mount_stats", "init")
        self.assertEqual(r[1], {"formats": 0, "reads": 0})
        self.assertEqual(r[2]["err"], OK)

    def test_valid_png_color_depths_and_dimensions(self):
        for color, depths in ((0, (1, 2, 4, 8, 16)), (2, (8, 16)), (4, (8, 16)), (6, (8, 16))):
            for depth in depths:
                with self.subTest(color=color, depth=depth):
                    r = self.validate(png(3, 7, color=color, depth=depth))
                    self.assertEqual((r["valid"], r["width"], r["height"], r["frames"], r["format"]), (1, 3, 7, 1, 1))
        self.assertTrue(self.validate(png(320, 320))["valid"])

    def test_png_dimensions_crc_headers_and_truncation(self):
        data = png()
        bad_crc = bytearray(data)
        bad_crc[29] ^= 1
        cases = [png(0, 1), png(321, 1), png(1, 321), png(depth=3), png(color=1),
                 png(interlace=2), bytes(bad_crc), data + b"x", data[:8], b"", b"not an image"]
        cases.extend(data[:i] for i in range(8, len(data)))
        for data in cases:
            with self.subTest(size=len(data)):
                self.assertFalse(self.validate(data)["valid"])

    def test_png_zlib_exact_length_checksum_and_filters(self):
        raw = b"\0" + bytes(8)
        cases = [png(h=1, raw=b""), png(h=1, raw=raw + b"\0"), png(h=1, raw=raw[:-1]),
                 png(h=1, raw=b"\5" + bytes(8)), png(compressed=zlib.compress(bytes(2000000))),
                 png(compressed=zlib.compress(bytes(18)) + b"junk"),
                 png(compressed=zlib.compress(bytes(18))[:-1] + b"\xff")]
        for data in cases:
            self.assertFalse(self.validate(data)["valid"])

    def test_png_chunk_order_unknown_critical_and_apng(self):
        for data in (png(before=chunk(b"ABCD")), png(before=chunk(b"abca")),
                     png(before=chunk(b"acTL", struct.pack(">II", 1, 0))),
                     png(before=chunk(b"IHDR", bytes(13))), png(after=chunk(b"IDAT", b"x")),
                     png(after=chunk(b"tEXt") + chunk(b"IDAT", b"x")),
                     png(before=chunk(b"tRNS", bytes(2))), png(before=chunk(b"PLTE", bytes(2)))):
            self.assertFalse(self.validate(data)["valid"])
        self.assertTrue(self.validate(png(before=chunk(b"tEXt", b"label\0pet")))["valid"])

    def test_png_palette_indices_all_filters_and_packed_bits(self):
        palette = chunk(b"PLTE", bytes(6))
        for depth in (1, 2, 4, 8):
            self.assertTrue(self.validate(png(color=3, depth=depth, before=palette))["valid"])
        for filt in range(5):
            # First pixel is 2 regardless of filter, but palette only has 0/1.
            data = png(w=1, h=1, color=3, raw=bytes([filt, 2]), before=palette)
            self.assertFalse(self.validate(data)["valid"])
        for raw in (b"\0\0\2\xff", b"\0\0\3\2", b"\0\0\4\2"):
            self.assertFalse(self.validate(png(1, 2, color=3, raw=raw, before=palette))["valid"])
        for depth, index in ((2, 0x80), (4, 0x20)):
            self.assertFalse(self.validate(png(1, 1, color=3, depth=depth, raw=bytes([0, index]), before=palette))["valid"])
        self.assertFalse(self.validate(png(color=3))["valid"])
        self.assertFalse(self.validate(png(color=0, before=palette))["valid"])
        self.assertFalse(self.validate(png(color=3, before=palette + palette))["valid"])

    def test_png_adam7_size_and_passes(self):
        raw = b""
        for x, y, dx, dy in ((0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4),
                             (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)):
            pw, ph = (9 - x + dx - 1) // dx, (11 - y + dy - 1) // dy
            raw += (b"\0" + bytes(pw * 4)) * ph
        self.assertTrue(self.validate(png(9, 11, interlace=1, raw=raw))["valid"])
        self.assertFalse(self.validate(png(9, 11, interlace=1, raw=raw[:-1]))["valid"])
        self.assertTrue(self.validate(png(1, 1, interlace=1, raw=bytes(5)))["valid"])

    def test_gif_frame_limit_and_bounds(self):
        self.assertEqual(self.validate(gif(frames=128))["frames"], 128)
        self.assertTrue(self.validate(gif(320, 320, rect=(319, 319, 1, 1)))["valid"])
        for data in (gif(frames=0), gif(frames=129), gif(321, 1, rect=(0, 0, 1, 1)),
                     gif(rect=(0, 0, 0, 1)), gif(rect=(1, 0, 1, 1)), gif(indices=[2]),
                     gif(indices=[]), gif(indices=[0, 1]), gif(min_code=1), gif(min_code=9)):
            self.assertFalse(self.validate(data)["valid"])

    def test_gif_extensions_truncation_and_trailing_data(self):
        gce = b"!\xf9\4\1\0\0\1\0"
        self.assertTrue(self.validate(gif(control=gce))["valid"])
        self.assertTrue(self.validate(gif(control=b"!\xfe\3pet\0"))["valid"])
        self.assertTrue(self.validate(gif(control=b"!\xff\x0bNETSCAPE2.0\3\1\0\0\0"))["valid"])
        for control in (gce[:-1], gce[:6] + b"\2\0", b"!\xf9\4\x20\0\0\0\0",
                        b"!\xf9\4\x10\0\0\0\0", b"!\1\0", gce + gce):
            self.assertFalse(self.validate(gif(control=control))["valid"])
        data = gif()
        for i in range(len(data)):
            self.assertFalse(self.validate(data[:i])["valid"])
        self.assertFalse(self.validate(data + b"junk")["valid"])

    def test_real_encoder_gif_lzw_widths_local_tables_interlace(self):
        try:
            from PIL import Image
        except ImportError:
            self.skipTest("Pillow optional encoder corpus unavailable")
        for dimensions in ((1, 1), (32, 32), (320, 320)):
            images = []
            for offset in (0, 17, 90):
                im = Image.new("P", dimensions)
                im.putpalette([component for i in range(256) for component in (i, 255 - i, i // 2)])
                im.putdata([(i * 113 + i // 19 + offset) % 256 for i in range(im.width * im.height)])
                images.append(im)
            stream = io.BytesIO()
            images[0].save(stream, format="GIF", save_all=True, append_images=images[1:], loop=0,
                           duration=50, transparency=0, disposal=2, interlace=True)
            self.assertTrue(self.validate(stream.getvalue())["valid"], dimensions)

    def test_psram_budget_failures_return_no_mem_and_keep_old_file(self):
        r = self.run_commands("init", self.upload(), "meta 0", "alloc_fail 1", self.upload(), "meta 0")
        self.assertEqual(r[4]["err"], NOMEM)
        self.assertEqual(r[2], r[5])
        shutil.rmtree(self.store); self.store.mkdir()
        r = self.run_commands("init", "psram_largest 16", self.upload(), "meta 0")
        self.assertEqual(r[2]["err"], NOMEM)
        self.assertFalse(r[3]["present"])
        shutil.rmtree(self.store); self.store.mkdir()
        r = self.run_commands("init", "psram_free 16", self.upload(), "meta 0")
        self.assertEqual(r[2]["err"], NOMEM)
        self.assertFalse(r[3]["present"])
        shutil.rmtree(self.store); self.store.mkdir()
        r = self.run_commands("init", "psram_free 90", self.upload(), "meta 0")
        self.assertEqual(r[2]["err"], NOMEM)
        self.assertFalse(r[3]["present"])

    def test_upload_metadata_and_all_slots(self):
        r = self.run_commands("init", *(self.upload(i) for i in range(16)), *(f"meta {i}" for i in range(16)))
        for response in r[:17]:
            self.assertEqual(response["err"], OK)
        for i, meta in enumerate(r[17:]):
            self.assertEqual((meta["present"], meta["width"], meta["height"], meta["frames"]), (1, 2, 2, 1))
            self.assertEqual(meta["sha256"], self.hash)
            self.assertEqual(meta["bytes"], self.image.stat().st_size)
            self.assertRegex(meta["source"], rf"^D:s{i:02d}-[0-9a-f]{{16}}\.png$")
        self.assertEqual(len(list(self.store.iterdir())), 16)

    def test_upload_hash_size_slot_and_offsets(self):
        n = self.image.stat().st_size
        r = self.run_commands("init", self.upload(digest="0" * 64), "present 0", self.upload(digest=self.hash.upper()),
                              "begin 16 1 " + self.hash, "begin 0 0 " + self.hash,
                              "begin 0 524289 " + self.hash, "begin 0 1 bad",
                              f"begin 0 {n} {self.hash}", f"chunk 1 {self.image} 1", "null_chunk",
                              f"chunk 0 {self.image} {n}", "finish", "finish")
        self.assertEqual([x.get("err") for x in r], [OK, CRC, None, OK, ARG, SIZE, SIZE, ARG, OK, ARG, ARG, OK, OK, STATE])
        self.assertFalse(r[2]["present"])
        self.assertFalse((self.store / "upload.tmp").exists())

    def test_upload_enabled_begin_chunk_finish_and_abort(self):
        n = self.image.stat().st_size
        r = self.run_commands("init", "enabled 0", self.upload(), "enabled 1", f"begin 0 {n} {self.hash}",
                              "enabled 0", f"chunk 0 {self.image} {n}", "finish", "enabled 1",
                              f"begin 0 {n} {self.hash}", f"chunk 0 {self.image} {n}", "enabled 0", "finish",
                              "enabled 1", f"begin 0 {n} {self.hash}", "finish", self.upload(),
                              f"begin 0 {n} {self.hash}", "abort", "meta 0")
        for index, expected in ((2, STATE), (6, STATE), (7, STATE), (12, STATE), (15, SIZE), (16, OK)):
            self.assertEqual(r[index]["err"], expected)
        self.assertTrue(r[-1]["present"])
        self.assertFalse((self.store / "upload.tmp").exists())

    def test_io_failure_or_invalid_image_preserves_previous_version(self):
        invalid = self.fixture(b"bad image")
        for fault in ("write", "sync", "rename"):
            with self.subTest(fault=fault):
                r = self.run_commands("init", self.upload(), "meta 0", f"fault {fault}", self.upload(), "meta 0")
                self.assertEqual(r[4]["err"], FAIL)
                self.assertEqual(r[2], r[5])
        r = self.run_commands("init", "meta 0", self.upload(path=invalid, digest=hashlib.sha256(invalid.read_bytes()).hexdigest()), "meta 0")
        self.assertEqual(r[2]["err"], RESPONSE)
        self.assertEqual(r[1], r[3])

    def test_pending_and_displayed_versions_survive_replace_and_delete(self):
        r = self.run_commands("init", self.upload(), "action 1 0", "source 1 0", "display", "meta 0",
                              self.upload(), "pins", "meta 0", "source 1 0", "pins", "display", "collect",
                              "pins", "delete 0", "pins", "present 0", "source 1 0", "display", "collect", "pins")
        old, new = r[5]["source"], r[8]["source"]
        self.assertNotEqual(old, new)
        self.assertEqual(r[7], {"displayed": 1, "pending": 1, "display_exists": 1, "pending_exists": 1})
        self.assertTrue(r[10]["display_exists"])
        self.assertTrue(r[15]["display_exists"])
        self.assertFalse(r[16]["present"])
        self.assertEqual(r[17]["source"], "")
        self.assertFalse(r[20]["displayed"])
        self.assertFalse((self.store / old[2:]).exists())
        self.assertFalse((self.store / new[2:]).exists())
        self.assertEqual([p.suffix for p in self.store.iterdir()], [".del"])

    def test_pending_pin_before_display_acknowledgement(self):
        r = self.run_commands("init", self.upload(), "action 1 0", "source 1 0", self.upload(), "pins", "display", "pins")
        self.assertTrue(r[5]["pending_exists"])
        self.assertTrue(r[7]["display_exists"])
        self.assertEqual(len(list(self.store.glob("*.png"))), 2)

    def test_unlink_failure_retry_and_delete_atomicity(self):
        r = self.run_commands("init", self.upload(), "fault unlink", self.upload(), "collect", "meta 0",
                              "fault rename", "delete 0", "meta 0")
        self.assertEqual(r[7]["err"], FAIL)
        self.assertEqual(r[5], r[8])
        self.assertEqual(len(list(self.store.glob("*.png"))), 1)

    def test_restart_recovery_and_tombstone_prevent_resurrection(self):
        r = self.run_commands("init", self.upload(), "action 1 0", "source 1 0", "display", "delete 0")
        self.assertEqual(r[-1]["err"], OK)
        self.assertEqual(len(list(self.store.iterdir())), 2)
        (self.store / "upload.tmp").write_bytes(b"partial")
        r = self.run_commands("init", "present 0", "delete 0")
        self.assertFalse(r[1]["present"])
        self.assertEqual(r[2]["err"], NOTFOUND)
        self.assertEqual([p.suffix for p in self.store.iterdir()], [".del"])

    def test_restart_validates_latest_cleans_older_but_ignores_unknown_files(self):
        (self.store / "s00-0000000000000001.png").write_bytes(png())
        (self.store / "s00-0000000000000002.png").write_bytes(b"corrupt")
        (self.store / "s01-0000000000000003.png").write_bytes(gif())
        (self.store / "s16-0000000000000004.png").write_bytes(png())
        r = self.run_commands("init", "present 0", "present 1", self.upload(2), "meta 2")
        self.assertFalse(r[1]["present"])
        self.assertFalse(r[2]["present"])
        self.assertEqual(r[4]["version"], 4)
        self.assertFalse((self.store / "s00-0000000000000001.png").exists())
        self.assertTrue((self.store / "s16-0000000000000004.png").exists())

    def test_mode_mapping_happy_disabled_and_invalid_modes(self):
        commands = ["init", self.upload(), self.upload(1), "extras 0"]
        commands += [f"action {i} 0" for i in range(7)] + ["action 7 1"]
        commands += [f"source {i} 0" for i in range(7)] + ["source 1 1", "source 7 0", "source -1 0",
                                                                    "enabled 0", "source 1 0"]
        r = self.run_commands(*commands)
        for response in r[12:19]:
            self.assertIn("D:s00-", response["source"])
        self.assertIn("D:s01-", r[19]["source"])
        self.assertEqual(r[20]["source"], "")
        self.assertEqual(r[21]["source"], "")
        self.assertEqual(r[-1]["source"], "")

    def test_extras_stable_per_mode_entry_and_missing_slots_excluded(self):
        for mode in range(1, 5):
            r = self.run_commands("init", self.upload(0), self.upload(1), "action 0 0", f"action {mode} 0",
                                  "extras 32770", "rng 0", f"source {mode} 0", *([f"source {mode} 0"] * 20),
                                  self.upload(1), f"source {mode} 0")
            self.assertIn("D:s01-", r[7]["source"])
            self.assertTrue(all(item == r[7] for item in r[8:28]))
            self.assertNotEqual(r[7]["source"], r[-1]["source"])
            self.assertEqual(r[7]["rng"], r[-1]["rng"])

    def test_native_xiaoling_do_not_use_diy_assignments_or_builtin_extras_mask(self):
        r = self.run_commands("init", self.upload(), "action 1 0", "extras 0",
                              "image_source 1 0", "source 1 0", "image_source 1 1", "source 1 0",
                              "image_source 1 2", "source 1 0", "image_source 1 1", "extras 1",
                              "extras_source 1", "rng 0", "source 1 0", "extras_source 2", "source 1 0")
        self.assertEqual(r[5]["source"], "")
        self.assertEqual(r[7]["source"], "")
        self.assertIn("D:s00-", r[9]["source"])
        self.assertEqual(r[14]["source"], "")
        self.assertIn("D:s00-", r[16]["source"])

    def test_concurrent_publication_and_open_displayed_file(self):
        r = self.run_commands("init", self.upload(), f"stress {self.image} {self.hash}")
        self.assertEqual(r[-1]["err"], 0)


if __name__ == "__main__":
    unittest.main()
