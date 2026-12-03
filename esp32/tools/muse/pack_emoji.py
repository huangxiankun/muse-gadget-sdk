#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Prepare the 小聆 emoji pack for the device's SPIFFS assets partition.

Reads the 240x240 source GIFs and uses gifsicle to downscale each to
SIZE x SIZE (default 128) with -O3 optimisation, writing ASCII-named animated
GIFs to the output directory (default assets/xiaoling). ASCII names because
SPIFFS wants short, non-UTF8 filenames; the firmware maps each system mode to
one of them (see components/muse/muse_emoji.c).

Usage:
    python3 tools/muse/pack_emoji.py SOURCE_DIR [--out DIR] [--size 128]

Requires gifsicle:  brew install gifsicle
"""

import argparse
import pathlib
import subprocess
import sys


def convert(src, dst, size):
    """Resize + optimise one animated GIF with gifsicle (best inter-frame
    compression, native transparency/disposal handling)."""
    cmd = [
        "gifsicle", "--resize", f"{size}x{size}",
        "--colors", "256", "-O3", "--no-warnings",
        str(src), "-o", str(dst),
    ]
    subprocess.run(cmd, check=True)


# Source GIF (Chinese filename) -> ASCII output name.
# The first eight are the system states; the extra* ones are idle/speaking easter eggs.
MAP = {
    "15-hi.gif":            "boot.gif",
    "1-聆记帮你记.gif":       "idle.gif",
    "7-慢慢急不要来.gif":      "listening.gif",
    "11-我做事.gif":         "thinking.gif",
    "3-不错哟.gif":          "speaking.gif",
    "9-气死我了.gif":         "error.gif",
    "13-下班.gif":           "off.gif",
    "16-这么优秀.gif":        "happy.gif",
    # easter-egg pool
    "2-办不到.gif":          "extra1.gif",
    "4-垃圾产品.gif":         "extra2.gif",
    "5-卷死你们.gif":         "extra3.gif",
    "6-飞吻.gif":            "extra4.gif",
    "8-你听我狡辩.gif":        "extra5.gif",
    "10-送你一朵小发发.gif":    "extra6.gif",
    "12-无名之背.gif":        "extra7.gif",
    "14-相信计几.gif":        "extra8.gif",
}


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("source", help="directory holding the 16 source GIFs")
    ap.add_argument("--out", default=None, help="output dir (default: assets/xiaoling)")
    ap.add_argument("--size", type=int, default=128, help="output square size (default 128)")
    args = ap.parse_args(argv)

    repo = pathlib.Path(__file__).resolve().parent.parent.parent
    src_dir = pathlib.Path(args.source)
    out_dir = pathlib.Path(args.out) if args.out else repo / "assets" / "xiaoling"
    out_dir.mkdir(parents=True, exist_ok=True)

    if not src_dir.is_dir():
        print(f"source dir not found: {src_dir}", file=sys.stderr)
        return 2

    total = 0
    done = 0
    for src_name, out_name in MAP.items():
        src = src_dir / src_name
        if not src.exists():
            continue  # tolerate the alias entry above
        dst = out_dir / out_name
        convert(src, dst, args.size)
        kb = dst.stat().st_size // 1024
        total += dst.stat().st_size
        done += 1
        print(f"  {out_name:14s} {kb:5d} KB   <- {src_name}")

    print(f"\n{done} GIFs -> {out_dir}  ({total // 1024} KB total, {args.size}x{args.size})")
    if done < 16:
        print(f"WARNING: expected 16, wrote {done} — check the source filenames", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
