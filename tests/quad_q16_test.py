"""Run from the project root with python3 tests/quad_q16_test.py."""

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


MAGIC = b'ALTQQ16\x00'
WIDTH = 512
ONE = 1 << 16
LIMIT = 2 * ONE
BIAS = 768 * WIDTH
HEAD = 769 * WIDTH
OUT = 773 * WIDTH


def network(sign=0):
    if sign:
        weights = array('i', [LIMIT]) * HEAD
        weights.extend(array('i', [sign * LIMIT]) * (4 * WIDTH + 1))
    else:
        rng = random.Random(96135)
        weights = array('i', (rng.randrange(-3072, 3073) for _ in range(BIAS)))
        weights.extend(rng.randrange(2048, 63489) for _ in range(WIDTH))
        weights.extend(rng.randrange(-10240, 10241) for _ in range(4 * WIDTH))
        weights.append(-176)

        for row in range(768):
            offset = row * WIDTH
            # Keep exact clip boundaries alongside changing low bits and sums outside int16.
            weights[offset:offset + 7] = array('i', [row % 23 - 11, -LIMIT, LIMIT, 0, 0, 0, 0])
        weights[BIAS:BIAS + 7] = array('i', [ONE // 2, -LIMIT, LIMIT, 0, 1, ONE - 1, ONE])
        # Center the scores across zero using the always-saturated positive lane.
        for head in range(4):
            weights[HEAD + head * WIDTH + 2] += 5 * ONE // 8

    if weights.itemsize != 4:
        raise AssertionError('test requires 32-bit signed array elements')
    if sys.byteorder != 'little':
        weights.byteswap()
    return MAGIC + weights.tobytes()


def check_loader(raw):
    prepare = runpy.run_path('tools/build_nnue.py')['prepare']
    if prepare(raw) != ('Quad512Q16', WIDTH, raw[len(MAGIC):]):
        raise AssertionError('prepare changed the Q16 payload')

    invalid = [
        ('wrong magic', b'X' + raw[1:]),
        ('wrong terminator', raw[:len(MAGIC) - 1] + b'1' + raw[len(MAGIC):]),
        ('no header', raw[len(MAGIC):]),
        ('header only', MAGIC),
        ('truncated payload', raw[:-1]),
        ('oversized payload', raw + bytes(4)),
    ]
    for section, index in [('features', 0), ('hidden bias', BIAS), ('output head', HEAD), ('output bias', OUT)]:
        for value in [LIMIT + 1, -LIMIT - 1, -2**31]:
            corrupted = bytearray(raw)
            struct.pack_into('<i', corrupted, len(MAGIC) + 4 * index, value)
            invalid.append((f'{section} containing {value}', corrupted))

    for label, payload in invalid:
        try:
            prepare(bytes(payload))
        except ValueError:
            continue
        raise AssertionError(f'loader accepted {label}')
    print('Q16 format and signed parameter bounds passed.', flush=True)


def exercise(raw, sign=0):
    with TemporaryDirectory(dir='build', prefix='quad-q16-test-') as tmp:
        folder = Path(tmp).resolve().relative_to(Path.cwd().resolve())
        model = folder / 'model.bin'
        model.write_bytes(raw)
        subprocess.run([sys.executable, 'tools/build_nnue.py', folder.as_posix()],
                       env={**os.environ, 'EVALFILE': str(model)}, check=True)
        if (folder / 'net.bin').read_bytes() != raw[len(MAGIC):]:
            raise AssertionError('embedding changed the Q16 payload')

        digest = hashlib.sha256(raw).hexdigest()[:8].upper()
        header = folder / 'network.h'
        defines = set(header.read_text(encoding='ascii').splitlines())
        expected = {
            '#define ALTAIR_QUAD_WIDTH 512',
            '#define ALTAIR_QUAD_Q16 1',
            f'#define ALTAIR_NETWORK_ID "Quad512Q16 {digest}"',
        }
        if not expected <= defines:
            raise AssertionError(f'embedding missed defines {sorted(expected - defines)}')

        program = folder / ('check.exe' if os.name == 'nt' else 'check')
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', '-march=native', '-O2',
                        '-Isrc', '-include', str(header), 'tests/quad_q16_test.cpp',
                        'src/position.cpp', 'src/move.cpp', 'src/bitboard.cpp', 'src/useful.cpp',
                        'src/nnue.cpp', '-o', str(program)], check=True)
        subprocess.run([str(program), str(model), str(sign)], check=True)


if __name__ == '__main__':
    raw = network()
    check_loader(raw)
    Path('build').mkdir(exist_ok=True)
    exercise(raw)
    for sign in (1, -1):
        exercise(network(sign), sign)
