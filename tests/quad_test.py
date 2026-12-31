"""Run python3 tests/quad_test.py at the project root. Only a C++20 compiler is needed."""

from array import array
import os
from pathlib import Path
import random
import runpy
import subprocess
import sys
from tempfile import TemporaryDirectory


def compact(width):
    rng = random.Random(width)
    rows = array('h', (rng.randint(-80, 80) for _ in range(769 * width)))
    head = array('h', (rng.randint(-10, 10) for _ in range(4 * width)))
    # Guarantee a clipped lane with a signed byte boundary. +128 also forces
    # the 16-bit path on ARM machines that can normally use a byte readout.
    for i in range(768):
        rows[i * width] = 0
    rows[768 * width] = 300
    head[0] = 128 if width == 48 else -128
    return (rows + head + array('h', [-77])).tobytes()


def compact_wide(sign):
    width = 512
    weight = 127 if sign > 0 else 128
    full, tail = divmod((2**31 - 1) // 255**2, weight)
    # Activate the full signed endpoint while keeping opposing weights in
    # inactive lanes. The opposing +128 weight in the negative fixture
    # forces the 16-bit path on ARM machines with the byte readout.
    bias = array('h', [255]) * (full + 1) + array('h', [0]) * (width - full - 1)
    head = array('h', [sign * weight]) * full + array('h', [sign * tail])
    head += array('h', [-sign * weight]) * 100
    head += array('h', [0]) * (4 * width - len(head))
    output_bias = 32767 if sign > 0 else -32768
    return (array('h', [0]) * (768 * width) + bias + head + array('h', [output_bias])).tobytes()


def expanded(raw, width):
    step = 2 * width
    rows = [raw[i:i + step] for i in range(0, len(raw) - 2, step)]
    table = b''.join(rows[i] + rows[i ^ 7] for i in range(768))
    heads = b''.join(rows[i] for i in (769, 771, 770, 772))
    return table + rows[768] * 2 + heads + raw[-2:]


def check_loader():
    prepare = runpy.run_path('tools/build_nnue.py')['prepare']
    for layout, stride, maximum in [('Quad', 773, 512), ('Dual', 771, 1024)]:
        for width in range(16, maximum + 1, 16):
            data = bytes(2 * (stride * width + 1))
            if prepare(data) != (layout + str(width), width, data):
                raise AssertionError(f'{layout}{width} payload changed')
    for size in (7899152, 7899200):
        data = bytes(size)
        if prepare(data) != ('Ceres1024', None, data):
            raise AssertionError('Ceres payload changed')

    invalid = [b'', b'1', bytes(2 * (773 * 8 + 1)), bytes(2 * (773 * 528 + 1)),
               bytes(2 * (771 * 1040 + 1))]
    for index, value in [(0, 993), (768 * 64, -993), (-2, -129), (-2, 129)]:
        data = array('h', [0]) * (773 * 64 + 1)
        data[index] = value
        invalid.append(data.tobytes())
    # Safe individual values but unsafe same-sign dot product.
    data = array('h', [0]) * (769 * 512) + array('h', [127]) * (4 * 512)
    invalid.append((data + array('h', [0])).tobytes())
    for i, data in enumerate(invalid):
        try:
            prepare(data)
        except ValueError:
            continue
        raise AssertionError(f'invalid fixture {i} passed')
    print('Layout and integer bound checks passed.', flush=True)


def exercise(width, use_expansion, raw=None):
    if raw is None:
        raw = compact(width)
    data = expanded(raw, width) if use_expansion else raw
    with TemporaryDirectory(dir='build', prefix='quad-test-') as tmp:
        folder = Path(tmp).resolve().relative_to(Path.cwd().resolve())
        model = folder / 'model.bin'
        model.write_bytes(data)
        oracle = folder / 'compact.bin'
        oracle.write_bytes(raw)
        subprocess.run([sys.executable, 'tools/build_nnue.py', folder.as_posix()],
                       env={**os.environ, 'EVALFILE': str(model)}, check=True)
        if (folder / 'net.bin').read_bytes() != data:
            raise AssertionError('embedding changed the input file')

        program = folder / ('check.exe' if os.name == 'nt' else 'check')
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', '-march=native', '-O2',
                        '-Isrc', '-include', str(folder / 'network.h'), 'tests/quad_test.cpp',
                        'src/position.cpp', 'src/move.cpp', 'src/bitboard.cpp', 'src/useful.cpp',
                        'src/nnue.cpp', '-o', str(program)], check=True)
        subprocess.run([str(program), str(oracle)], check=True)


if __name__ == '__main__':
    check_loader()
    Path('build').mkdir(exist_ok=True)
    exercise(64, False)
    exercise(64, True)
    exercise(48, False)
    exercise(512, False, compact_wide(1))
    exercise(512, False, compact_wide(-1))
