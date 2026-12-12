#!/usr/bin/env python3
"""把官网用到的字形从完整字体里切出来，生成一支 woff2，替换掉 Google Fonts 那套
按 unicode-range 切片的 500 多个分片。

为什么：Google 的中文字体被切成一百来个子集，浏览器为了渲染一段中文得并发请求
几十个 woff2，每个都要一次往返。站点托管在境外，往返本来就慢，页面文字一多就
卡在等字体上。切成一整支以后，中文只发一个请求。

用法（改过页面文案后重跑一次）：

    python tools/subset-fonts.py                 # 从 website/ 下自动取文本
    python tools/subset-fonts.py --verify        # 只统计会切出多少字，不写文件

源字体不在仓库里（加起来 18MB），脚本会自己下载到 work/ 目录，可以反复运行。
依赖：pip install fonttools brotli
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import urllib.request
from pathlib import Path

# 站点根（website/），脚本放在 website/tools/ 下
ROOT = Path(__file__).resolve().parent.parent
FONT_DIR = ROOT / "assets" / "fonts"
WORK = ROOT / "tools" / "work"

# 参与取字的文本：页面、脚本里的中文字面量、线上版本公告
TEXT_SOURCES = [
    ROOT / "index.html",
    ROOT / "group.html",
    ROOT / "script.js",
    ROOT / "motion.js",
    ROOT / "version.txt",
]

# 页面里会出现但正文里不一定有的字符：标点、货币、箭头、勾叉
EXTRA_CHARS = (
    "　"  # 全角空格
    "·—…“”‘’（）【】《》〈〉、。，；：？！"
    "¥$€£％‰°±×÷≈≤≥←→↑↓★☆✓✔✕✖●○■□◆◇"
    "①②③④⑤⑥⑦⑧⑨⑩"
    "☼◐☾☀★☆"
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "0123456789"
    " #%&@+-*/=_|~^<>[]{}()'\"`.,:;!?\\"
)

FONTS = {
    # 变量字体：一支文件覆盖 100-900 全部字重，页面用到的 400/500/600/700/800 都在里面
    "noto-sans-sc": {
        "url": "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/notosanssc/NotoSansSC%5Bwght%5D.ttf",
        "file": "NotoSansSC.ttf",
        "out": "noto-sans-sc.woff2",
        "mode": "text",
    },
    "manrope": {
        "url": "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/manrope/Manrope%5Bwght%5D.ttf",
        "file": "Manrope.ttf",
        "out": "manrope.woff2",
        "mode": "latin",
    },
    "dm-mono-400": {
        "url": "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/dmmono/DMMono-Regular.ttf",
        "file": "DMMono-Regular.ttf",
        "out": "dm-mono-400.woff2",
        "mode": "latin",
    },
    "dm-mono-500": {
        "url": "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/dmmono/DMMono-Medium.ttf",
        "file": "DMMono-Medium.ttf",
        "out": "dm-mono-500.woff2",
        "mode": "latin",
    },
}

LATIN_RANGES = (
    "U+0000-00FF,U+0131,U+0152-0153,U+02BB-02BC,U+02C6,U+02DA,U+02DC,"
    "U+2000-206F,U+20AC,U+2122,U+2190-2193,U+2212,U+2215,U+FEFF,U+FFFD"
)


def collect_chars() -> set[str]:
    chars: set[str] = set(EXTRA_CHARS)
    for path in TEXT_SOURCES:
        if not path.exists():
            print(f"  ! 缺文件，跳过：{path}", file=sys.stderr)
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for ch in text:
            code = ord(ch)
            if code < 0x20 or 0xD800 <= code <= 0xDFFF:
                continue
            chars.add(ch)
    return chars


def ensure_source(url: str, name: str) -> Path:
    WORK.mkdir(parents=True, exist_ok=True)
    dst = WORK / name
    if dst.exists() and dst.stat().st_size > 1024:
        return dst
    print(f"  下载 {name} …")
    tmp = dst.with_suffix(dst.suffix + ".part")
    with urllib.request.urlopen(url, timeout=300) as resp, tmp.open("wb") as fh:
        shutil.copyfileobj(resp, fh)
    tmp.replace(dst)
    print(f"  {name}  {dst.stat().st_size:,} 字节")
    return dst


def subset(src: Path, out: Path, text_file: Path | None, unicodes: str | None) -> None:
    cmd = [
        sys.executable,
        "-m",
        "fontTools.subset",
        str(src),
        f"--output-file={out}",
        "--flavor=woff2",
        "--layout-features=kern,liga,clig,calt,ccmp,locl,mark,mkmk",
        "--name-IDs=1,2,3,4,6",
        "--drop-tables+=DSIG,VDMX,hdmx,LTSH",
    ]
    if text_file is not None:
        cmd.append(f"--text-file={text_file}")
    if unicodes is not None:
        cmd.append(f"--unicodes={unicodes}")
    subprocess.run(cmd, check=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--verify", action="store_true", help="只统计字符数，不生成文件")
    args = ap.parse_args()

    chars = collect_chars()
    cjk = [c for c in chars if 0x2E80 <= ord(c) <= 0x9FFF or 0xF900 <= ord(c) <= 0xFAFF]
    print(f"共收集 {len(chars)} 个字符，其中中日韩汉字/符号 {len(cjk)} 个")

    text_file = WORK / "chars.txt"
    WORK.mkdir(parents=True, exist_ok=True)
    text_file.write_text("".join(sorted(chars)), encoding="utf-8")

    if args.verify:
        print("--verify：不写字体文件")
        return 0

    FONT_DIR.mkdir(parents=True, exist_ok=True)
    total = 0
    for label, spec in FONTS.items():
        src = ensure_source(spec["url"], spec["file"])
        out = FONT_DIR / spec["out"]
        print(f"  切 {label} → {out.name}")
        if spec["mode"] == "text":
            subset(src, out, text_file=text_file, unicodes=None)
        else:
            subset(src, out, text_file=None, unicodes=LATIN_RANGES)
        size = out.stat().st_size
        total += size
        print(f"      {size:,} 字节")

    print(f"四支字体合计 {total:,} 字节（{total / 1024:.0f} KB）")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
