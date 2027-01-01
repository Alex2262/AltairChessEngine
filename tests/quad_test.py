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


def compact_q12():
    rng = random.Random(4096)
    rows = array('b', (rng.randint(-128, 127) for _ in range(768 * 64)))
    bias = array('h', (rng.randint(-80, 180) for _ in range(64)))
    head = array('h', (rng.randint(-10, 10) for _ in range(4 * 64)))
    scales = array('h', (rng.randint(1, 32767) for _ in range(64)))
    # Each perspective has one friendly king. Probe both sides of -1.5,
    # positive and negative ties, and values that overflow an int16 bias add.
    for i in range(768):
        king = int(i // 64 == 5)
        rows[i*64:i*64+6] = array('b', [-3*king]*3 + [king, 127, -128])
    bias[:6] = array('h', [200]*4 + [32767, -32768])
    scales[:6] = array('h', [2047, 2048, 2049, 2048, 32767, 32767])
    head[:6] = array('h', [128, -128, 128, 128, -128, 128])
    tail = bias + head + array('h', [-77])
    upload = b'ALQ64Q12' + rows.tobytes() + (tail + scales).tobytes()
    return upload, (array('h', rows) + tail).tobytes()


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
    upload, payload = compact_q12()
    if prepare(upload) != ('Quad64Q12', 64, payload):
        raise AssertionError('Q12 expansion mismatch')
    invalid.extend([upload[:-1], upload + b'x', b'x' + upload[1:]])
    for index, value in [(-1, 0), (-64, -1), (-66, 129), (-321, -129)]:
        bad = array('h', upload)
        bad[index] = value
        invalid.append(bad.tobytes())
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


def exercise(width, use_expansion, wide_weight=0, q12=False):
    if q12:
        data, payload = compact_q12()
        raw = data
    else:
        raw = compact_wide(wide_weight) if wide_weight else compact(width)
        payload = data = expanded(raw, width) if use_expansion else raw
    with TemporaryDirectory(dir='build', prefix='quad-test-') as tmp:
        folder = Path(tmp).resolve().relative_to(Path.cwd().resolve())
        model = folder / 'model.bin'
        model.write_bytes(data)
        oracle = folder / 'compact.bin'
        oracle.write_bytes(raw)
        subprocess.run([sys.executable, 'tools/build_nnue.py', folder.as_posix()],
                       env={**os.environ, 'EVALFILE': str(model)}, check=True)
        if (folder / 'net.bin').read_bytes() != payload:
            raise AssertionError('incorrect embedding')

        program = folder / ('check.exe' if os.name == 'nt' else 'check')
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', '-march=native', '-O2',
                        '-Isrc', '-include', str(folder / 'network.h'), 'tests/quad_test.cpp',
                        'src/position.cpp', 'src/move.cpp', 'src/bitboard.cpp', 'src/useful.cpp',
                        'src/nnue.cpp', '-o', str(program)], check=True)
        wide_sign = int(wide_weight > 0) - int(wide_weight < 0)
        subprocess.run([str(program), str(oracle), str(wide_sign)], check=True)


if __name__ == '__main__':
    check_loader()
    Path('build').mkdir(exist_ok=True)
    exercise(64, False)
    exercise(64, False, q12=True)
    if sys.argv[1:] == ['--quad64-only']:
        sys.exit(0)
    exercise(64, True)
    exercise(48, False)
    # The ARM byte path accepts +127 and -128. +128 selects the int16 path.
    for weight in (127, -128, 128):
        exercise(512, False, weight)
