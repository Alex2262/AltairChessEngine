"""Run python3 tests/quad_test.py at the project root. Only a C++20 compiler is needed."""

from array import array
import os
from pathlib import Path
import random
import runpy
import subprocess
import sys
from tempfile import TemporaryDirectory


def compact(width, signed_groups=False):
    rng = random.Random(width)
    rows = array('h', (rng.randint(-80, 80) for _ in range(769 * width)))
    head = array('h', (rng.randint(-10, 10) for _ in range(4 * width)))
    # Guarantee a clipped lane with a signed byte boundary. Quad48 +128
    # forces the 16-bit path on ARM machines that can use a byte readout.
    for i in range(768):
        rows[i * width] = 0
    rows[768 * width] = 300
    head[0] = 128 if width == 48 else -128
    if signed_groups:
        assert width == 512
        # Keep channel 0 eligible for padding. In canonical file order, 35
        # and 91 require the exceptional group and 127 requires the common
        # group. Their fixed, distinct activations give both groups nonzero
        # terms at the exact byte boundary in the engine parity runs.
        head[0] = -7
        for channel, activation in ((35, 193), (91, 241), (127, 300)):
            for i in range(768):
                rows[i * width + channel] = 0
            rows[768 * width + channel] = activation
        head[35] = -128
        head[2 * width + 35] = -128
        head[width + 91] = 128
        head[3 * width + 91] = 128
        head[127] = 128
        head[width + 127] = -128
        head[2 * width + 127] = 128
        head[3 * width + 127] = -128
    return (rows + head + array('h', [-77])).tobytes()


def compact_wide(weight):
    width = 512
    rows = array('h', [0]) * (768 * width)
    bias = array('h', [255]) * width
    # Perturb one nearly saturated lane to exercise deltas and truncation
    # while leaving each perspective's dot product well outside int32.
    for i in range(768):
        rows[i * width] = -1 - (i % 2)
    head = array('h', [weight]) * (4 * width)
    output_bias = 32767 if weight > 0 else -32768
    return (rows + bias + head + array('h', [output_bias])).tobytes()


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
    # Dual still rejects safe individual values with an oversized dot product.
    data = array('h', [0]) * (769 * 512) + array('h', [127]) * (2 * 512)
    invalid.append((data + array('h', [0])).tobytes())
    for i, data in enumerate(invalid):
        try:
            prepare(data)
        except ValueError:
            continue
        raise AssertionError(f'invalid fixture {i} passed')
    print('Layout and integer bound checks passed.', flush=True)


def exercise(width, use_expansion, wide_weight=0, signed_groups=False):
    raw = compact_wide(wide_weight) if wide_weight else compact(width, signed_groups)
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
        wide_sign = int(wide_weight > 0) - int(wide_weight < 0)
        layout = 'signed' if signed_groups else 'original'
        subprocess.run([str(program), str(oracle), str(wide_sign), layout], check=True)


if __name__ == '__main__':
    check_loader()
    Path('build').mkdir(exist_ok=True)
    exercise(64, False)
    exercise(64, True)
    exercise(48, False)
    # The ARM byte path accepts +127 and -128. An all-+128 head selects int16.
    for weight in (127, -128, 128):
        exercise(512, False, weight)
    exercise(512, False, signed_groups=True)
