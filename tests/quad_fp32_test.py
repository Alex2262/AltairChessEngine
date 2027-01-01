"""Run from the project root with python3 tests/quad_fp32_test.py."""

from array import array
import hashlib
import os
from pathlib import Path
import random
import runpy
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


MAGIC = b'ALTQF32\x00'
WIDTH = 512
BIAS = 768 * WIDTH
HEAD = 769 * WIDTH
OUT = 773 * WIDTH


def floating_network():
    rng = random.Random(96135)
    weights = array('f', (rng.randrange(-192, 193) / 4096 for _ in range(BIAS)))
    weights.extend(rng.randrange(32, 992) / 1024 for _ in range(WIDTH))
    weights.extend(rng.randrange(-160, 161) / 1024 for _ in range(4 * WIDTH))
    weights.append(-11 / 4096)

    for row in range(768):
        # Tiny deltas on a nonzero bias expose a float32 accumulator.
        weights[row * WIDTH] = (row % 23 - 11) / (1 << 30)
    weights[BIAS] = 0.5
    weights[BIAS + 1] = -2.0
    weights[BIAS + 2] = 2.0
    # Shift the saturated lane so positions in the fixture span both score signs.
    for head in range(4):
        weights[HEAD + head * WIDTH + 2] += 21 / 32

    if sys.byteorder != 'little':
        weights.byteswap()
    return MAGIC + weights.tobytes()


def check_loader(raw):
    prepare = runpy.run_path('tools/build_nnue.py')['prepare']
    if prepare(raw) != ('Quad512FP32', WIDTH, raw[len(MAGIC):]):
        raise AssertionError('prepare changed the floating payload')

    invalid = [
        ('wrong magic', b'X' + raw[1:]),
        ('wrong terminator', MAGIC[:-1] + b'1' + raw[len(MAGIC):]),
        ('no header', raw[len(MAGIC):]),
        ('header only', MAGIC),
        ('truncated payload', raw[:-4]),
        ('oversized payload', raw + bytes(4)),
    ]
    for section, index in [('features', 0), ('hidden bias', BIAS), ('output head', HEAD), ('output bias', OUT)]:
        for value in [float('nan'), float('inf'), -float('inf'), 2 + 2**-22, -2 - 2**-22]:
            corrupted = bytearray(raw)
            struct.pack_into('<f', corrupted, len(MAGIC) + 4 * index, value)
            invalid.append((f'{section} containing {value}', bytes(corrupted)))

    for label, payload in invalid:
        try:
            prepare(payload)
        except ValueError:
            continue
        raise AssertionError(f'loader accepted {label}')
    print('Floating format and weight validation passed.', flush=True)


def exercise(raw):
    Path('build').mkdir(exist_ok=True)
    with TemporaryDirectory(dir='build', prefix='quad-fp32-test-') as tmp:
        folder = Path(tmp).resolve().relative_to(Path.cwd().resolve())
        model = folder / 'model.bin'
        model.write_bytes(raw)
        subprocess.run([sys.executable, 'tools/build_nnue.py', folder.as_posix()],
                       env={**os.environ, 'EVALFILE': str(model)}, check=True)
        if (folder / 'net.bin').read_bytes() != raw[len(MAGIC):]:
            raise AssertionError('embedding changed the floating payload')

        digest = hashlib.sha256(raw).hexdigest()[:8].upper()
        header = folder / 'network.h'
        defines = set(header.read_text(encoding='ascii').splitlines())
        expected = {
            '#define ALTAIR_QUAD_WIDTH 512',
            '#define ALTAIR_QUAD_FP32 1',
            f'#define ALTAIR_NETWORK_ID "Quad512FP32 {digest}"',
        }
        if not expected <= defines:
            raise AssertionError(f'embedding missed defines {sorted(expected - defines)}')

        program = folder / ('check.exe' if os.name == 'nt' else 'check')
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', '-march=native', '-O2',
                        '-Isrc', '-include', str(header), 'tests/quad_fp32_test.cpp',
                        'src/position.cpp', 'src/move.cpp', 'src/bitboard.cpp', 'src/useful.cpp',
                        'src/nnue.cpp', '-o', str(program)], check=True)
        subprocess.run([str(program), str(model)], check=True)


if __name__ == '__main__':
    raw = floating_network()
    check_loader(raw)
    exercise(raw)
