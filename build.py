#!/usr/bin/env python3
"""Сборка xreal-iptv.

  ./build.py            aarch64-linux-musl, статический, для очков (zig cc)
  ./build.py --host     под текущий Mac/Linux, для тестов

zig ставится через brew (или https://ziglang.org). BearSSL и miniz лежат в
third_party/src и компилируются вместе с сервером — на очках нет libssl.
"""
import argparse
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SRC = [ROOT / 'src' / s for s in ('iptv.c', 'net.c', 'miniz.c', 'miniz_tinfl.c')]
BEARSSL = sorted((ROOT / 'third_party/bearssl/src').rglob('*.c'))
OUT = ROOT / 'dist'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--host', action='store_true', help='собрать под хост, не для очков')
    p.add_argument('--cc', default=None, help='компилятор (по умолчанию zig cc / cc)')
    args = p.parse_args()

    OUT.mkdir(exist_ok=True)
    target = OUT / ('iptv-host' if args.host else 'iptv')
    if args.cc:
        cc = args.cc.split()
    elif args.host:
        cc = ['cc']
    else:
        cc = ['zig', 'cc', '-target', 'aarch64-linux-musl']
    cmd = cc + ['-O2', '-std=gnu17', '-DMINIZ_NO_DEFLATE_APIS', '-w',
                f'-I{ROOT}/third_party/bearssl/inc', f'-I{ROOT}/third_party/bearssl/src',
                f'-I{ROOT}/src', *map(str, SRC), *map(str, BEARSSL), '-o', str(target),
                '-lpthread']
    if not args.host:
        cmd += ['-static', '-s']   # статический и без отладочных символов
    print(' '.join(cmd))
    subprocess.run(cmd, check=True)
    print(f'{target} ({target.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
