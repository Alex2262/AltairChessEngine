"""Run python3 tests/quad_test.py at the project root. Only a C++20 compiler is needed."""

import argparse
from array import array
import hashlib
import os
from pathlib import Path
import platform
import random
import runpy
import subprocess
import sys
from tempfile import TemporaryDirectory

MIXED_FINE = 256


def compact(width, *, step=1, feature_overflow=False, head_overflow=False):
    rng = random.Random(width)
    rows = array('h', (rng.randint(-80, 80) for _ in range(769 * width)))
    head = array('h', (rng.randint(-10, 10) for _ in range(4 * width)))
    # Guarantee a clipped lane and signed byte boundary features. The two
    # overflow fixtures put +128 in either a feature row or the head alone.
    for i in range(768):
        rows[i * width] = 0
    rows[768 * width] = 301
    rows[8 * width + 1], rows[8 * width + 2] = -128, 127
    if step == 3:
        # Force out-of-byte quiet and capture deltas in both NEON halves.
        # The move list includes e2-e4 and e5xf6 e.p. against the pawn on f5.
        for row, code in [(12, -128), (28, 127), (36, -128), (45, 127), (384 + 37, -128)]:
            rows[row * width + 1] = code
            rows[row * width + 9] = -1 - code
        for i in range(768 * width):
            rows[i] *= step
    if feature_overflow:
        rows[8 * width + 1] = 128
    head[0] = 128 if head_overflow else -128
    return (rows + head + array('h', [-77])).tobytes()


def compact_wide(weight, step=1):
    width = 512
    rows = array('h', [0]) * (768 * width)
    bias = array('h', [255]) * width
    # Perturb one nearly saturated lane to exercise deltas and truncation
    # while leaving each perspective's dot product well outside int32.
    for i in range(768):
        rows[i * width] = step * (-1 - (i % 2))
        if step == 3:
            # Force the step-3 path over the fallback to unit step.
            rows[i * width + 1] = step * (-128 if i % 2 else 127)
    head = array('h', [weight]) * (4 * width)
    output_bias = 32767 if weight > 0 else -32768
    return (rows + bias + head + array('h', [output_bias])).tobytes()


def compact_mixed(fine_count=253, coarse_count=253):
    width = 512
    lanes = list(range(width))
    random.Random(42).shuffle(lanes)
    fine = lanes[:fine_count]
    coarse = lanes[fine_count:fine_count + coarse_count]
    either = sorted(lanes[fine_count + coarse_count:])
    rows = array('h', [0]) * (768 * width)
    for row in range(768):
        offset = row * width
        for i in fine:
            rows[offset + i] = (row + i) % 97 - 48
        for i in coarse + either:
            rows[offset + i] = 3 * ((row + 2 * i) % 81 - 40)
    # The original channels are interleaved. Across legal quiet and capture
    # moves, use signed-byte extremes in both halves of the affected blocks.
    for row, code in [(12, -128), (28, 127), (36, -128), (45, 127), (384 + 37, -128)]:
        for i in fine:
            rows[row * width + i] = code if i % 2 else -1 - code
        for i in coarse:
            rows[row * width + i] = 3 * (code if i % 2 else -1 - code)
    bias = array('h', (64 + i % 193 for i in lanes))
    head = array('h', ((17 * i + 23 * h) % 256 - 128 for h in range(4) for i in range(width)))
    raw = (rows + bias + head + array('h', [-12345])).tobytes()
    fill = MIXED_FINE - fine_count
    order = sorted(fine + either[:fill]) + sorted(coarse + either[fill:])
    return raw, order


def mixed_expected(raw, order):
    """Encode a fixture with a known permutation independently of the builder."""
    width = 512
    words = array('h', raw)
    code = array('b', (words[offset + original] // (3 if lane >= MIXED_FINE else 1)
                       for offset in range(0, 768 * width, width)
                       for lane, original in enumerate(order)))
    tail = array('h', (words[offset + original] for offset in range(768 * width, 773 * width, width)
                       for original in order))
    return code.tobytes() + tail.tobytes() + raw[-2:]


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


def check_packing():
    builder = runpy.run_path('tools/build_nnue.py')
    pack = builder['pack_quad_features']
    prepare = builder['prepare']
    width = 16
    rows_end = 768 * width
    step3 = compact(width, step=3)
    overlaps = array('h', step3)
    for i in range(rows_end):
        overlaps[i] = (-126, 126)[i % 2]
    for raw, step in [(compact(width), 1), (step3, 3), (overlaps.tobytes(), 1)]:
        layout = prepare(raw)
        actual_step, payload = pack(*layout)
        decoded = array('h', (x * step for x in array('b', payload[:rows_end])))
        if actual_step != step or decoded.tobytes() + payload[rows_end:] != raw:
            raise AssertionError(f'step {step} changed a feature, head, or bias')
    for raw in (compact(width), step3):
        for index, value in [(17, -387), (rows_end - 1, 384), (rows_end - 1, 128),
                             (rows_end + width, 128)]:
            words = array('h', raw)
            words[index] = value
            data = words.tobytes()
            if pack(*prepare(data)) != (0, data):
                raise AssertionError(f'word fallback failed for value {value} at index {index}')
    for name, net_width, data in [('Dual32', 32, expanded(step3, width)),
                                  ('Ceres1024', None, b'ceres')]:
        if pack(name, net_width, data) != (0, data):
            raise AssertionError(f'{name} payload changed')
    for fine_count, coarse_count in ((253, 253), (256, 256), (256, 1), (1, 256)):
        data, order = compact_mixed(fine_count, coarse_count)
        if pack(*prepare(data)) != ('mixed', mixed_expected(data, order)):
            raise AssertionError(f'mixed byte payload failed for {fine_count}/{coarse_count} exclusive columns')
    for fine_count, coarse_count in ((255, 257), (257, 255)):
        data, _ = compact_mixed(fine_count, coarse_count)
        if pack(*prepare(data)) != (0, data):
            raise AssertionError('mixed packing exceeded the capacity of a fixed segment')
    data, order = compact_mixed()
    for index, value in [(order[0], 128), (order[MIXED_FINE], 384), (order[-1], -387),
                         (769 * 512, 128)]:
        malformed = array('h', data)
        malformed[index] = value
        decoded = malformed.tobytes()
        if pack(*prepare(decoded)) != (0, decoded):
            raise AssertionError(f'mixed word fallback failed for value {value} at index {index}')
    all_overlap = bytes(2 * (773 * 512 + 1))
    uniform_coarse = compact(512, step=3)
    for data, expected_step in ((all_overlap, 1), (uniform_coarse, 3)):
        if pack(*prepare(data))[0] != expected_step:
            raise AssertionError('uniform step lost precedence over mixed packing')
    print('Exact step 1, step 3 and mixed packing, precedence, and word fallbacks passed.', flush=True)


def exercise(width, use_expansion, wide_weight=0, step=0, *, arch_flags,
             feature_overflow=False, head_overflow=False, mixed=False, mixed_fallback=False):
    if mixed or mixed_fallback:
        raw, order = compact_mixed()
        if mixed and wide_weight:
            # Preserve a nontrivial permutation and stress the reduction.
            # The quiet/capture deltas remain nonzero, and every activation
            # stays near saturation on a legal board (at most 32 pieces).
            words = array('h', raw)
            for row in range(768):
                for lane, col in enumerate(order):
                    words[row * width + col] = (-(row % 2) if lane < MIXED_FINE else -3 * (row % 2))
            for col in order[MIXED_FINE:]:
                words[col] = 381
            words[768 * width:769 * width] = array('h', [255]) * width
            words[769 * width:-1] = array('h', [wide_weight]) * (4 * width)
            raw = words.tobytes()
        if mixed_fallback:
            words = array('h', raw)
            words[order[MIXED_FINE]] = 128
            raw = words.tobytes()
    elif wide_weight:
        raw = compact_wide(wide_weight, step or 1)
    else:
        raw = compact(width, step=step or 1, feature_overflow=feature_overflow, head_overflow=head_overflow)
    data = expanded(raw, width) if use_expansion else raw
    with TemporaryDirectory(dir='build', prefix='quad-test-') as tmp:
        folder = Path(tmp).resolve().relative_to(Path.cwd().resolve())
        model = folder / 'model.bin'
        model.write_bytes(data)
        oracle = folder / 'compact.bin'
        oracle.write_bytes(raw)
        subprocess.run([sys.executable, 'tools/build_nnue.py', folder.as_posix()],
                       env={**os.environ, 'EVALFILE': str(model)}, check=True)
        if mixed:
            expected = mixed_expected(data, order)
        elif step:
            rows_end = 2 * 768 * width
            rows = array('b', (x // step for x in array('h', data[:rows_end]))).tobytes()
            expected = rows + data[rows_end:]
        else:
            expected = data
        if (folder / 'net.bin').read_bytes() != expected:
            raise AssertionError('embedding changed the integer weights')
        header = (folder / 'network.h').read_text().splitlines()
        byte_define = '#define ALTAIR_QUAD_BYTE_FEATURES '
        defined_steps = [line for line in header if line.startswith(byte_define)]
        declared_step = 1 if mixed else step
        if defined_steps != ([byte_define + str(declared_step)] if declared_step else []):
            raise AssertionError('incorrect embedded feature type')
        mix_define = '#define ALTAIR_QUAD_MIXED_FEATURES '
        if [line for line in header if line.startswith(mix_define)] != ([mix_define + str(MIXED_FINE)] if mixed else []):
            raise AssertionError('incorrect mixed segment boundary')
        digest = hashlib.sha256(data).hexdigest()[:8].upper()
        if mixed and f'#define ALTAIR_NETWORK_ID "Quad512 {digest}"' not in header:
            raise AssertionError('mixed packing changed the original upload identity')

        program = folder / ('check.exe' if os.name == 'nt' else 'check')
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', *arch_flags, '-O2',
                        '-Isrc', '-include', str(folder / 'network.h'), 'tests/quad_test.cpp',
                        'src/position.cpp', 'src/move.cpp', 'src/bitboard.cpp', 'src/useful.cpp',
                        'src/nnue.cpp', '-o', str(program)], check=True)
        wide_sign = int(wide_weight > 0) - int(wide_weight < 0)
        oracle_args = [str(program), str(oracle), str(wide_sign)]
        if mixed:
            oracle_args.append(' '.join(map(str, order)))
        subprocess.run(oracle_args, check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--portable', action='store_true',
                       help='use baseline Armv8-A on ARM64 and the compiler default elsewhere')
    modes.add_argument('--scalar', action='store_true', help='use the scalar evaluator paths')
    modes.add_argument('--packing-only', action='store_true', help='check packing without a compiler')
    args = parser.parse_args()
    check_packing()
    if args.packing_only:
        sys.exit(0)
    check_loader()

    if args.scalar:
        arch_flags = ['-U__ARM_NEON', '-U__ARM_FEATURE_MATMUL_INT8', '-U__AVX2__', '-U__AVX512F__']
    elif args.portable:
        arch_flags = ['-march=armv8-a'] if platform.machine().lower() in {'aarch64', 'arm64'} else []
    else:
        arch_flags = ['-march=native']

    Path('build').mkdir(exist_ok=True)
    exercise(64, False, step=1, arch_flags=arch_flags)
    exercise(64, False, step=3, arch_flags=arch_flags)
    exercise(64, True, arch_flags=arch_flags)
    exercise(48, False, step=1, arch_flags=arch_flags)
    exercise(48, False, step=3, arch_flags=arch_flags)
    exercise(48, False, feature_overflow=True, arch_flags=arch_flags)
    exercise(48, False, head_overflow=True, arch_flags=arch_flags)
    # The ARM byte path accepts +127 and -128. +128 selects the int16 path.
    for weight in (127, -128, 128):
        exercise(512, False, weight, step=int(weight != 128), arch_flags=arch_flags)
    exercise(512, False, 127, step=3, arch_flags=arch_flags)
    exercise(512, False, mixed=True, arch_flags=arch_flags)
    exercise(512, False, -128, mixed=True, arch_flags=arch_flags)
    exercise(512, False, mixed_fallback=True, arch_flags=arch_flags)
