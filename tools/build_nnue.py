"""Embed the OpenBench network for this build in a private build directory."""
import hashlib
import os
from pathlib import Path
import re
import sys


CERES_BYTES = 2 * (3857 * 1024 + 8)
KING512_WIDTH = 512
KING512_FT_ROWS = 8 * 768
KING512_BUCKETS = 8
KING512_BYTES = 2 * ((KING512_FT_ROWS + 1 + 2 * KING512_BUCKETS) * KING512_WIDTH
                    + KING512_BUCKETS)
THREAT512_BYTES = 2 * 5 * 64 * KING512_WIDTH
THREAT512_MAX_ACTIVE = 15


def expand_quad(data, width):
    # Pair the usual perspective with its file-reflected view in every row.
    stride = 2 * width
    rows = [data[i:i + stride] for i in range(0, len(data) - 2, stride)]
    features = b''.join(rows[i] + rows[i ^ 7] for i in range(768))
    # Compact order is mover, opponent, mirrored mover, mirrored opponent.
    heads = b''.join(rows[769 + i] for i in (0, 2, 1, 3))
    return features + rows[768] * 2 + heads + data[-2:]


def check_threat512_accumulators(weights, bias, threat_weights):
    width = KING512_WIDTH
    bucket_size = 768 * width

    def extremes(values, limit):
        ordered = sorted(values)
        return (sum(min(0, value) for value in ordered[:limit]),
                sum(max(0, value) for value in ordered[-limit:]))

    # A legal board contributes at most 32 distinct rows from one king bucket.
    # Mirroring permutes these rows. Each threat prefix adds at most 15 distinct
    # rows, and excluding the other signs bounds every prefix including zero.
    # Base updates may transiently wrap, but only their completed modulo-2^16
    # sum is consumed as a signed value.
    for lane, lane_bias in enumerate(bias):
        threat_lower, threat_upper = extremes(threat_weights[lane::width], THREAT512_MAX_ACTIVE)
        for start in range(0, len(weights), bucket_size):
            lower, upper = extremes(weights[start + lane:start + bucket_size:width], 32)
            if lane_bias + lower + threat_lower < -32768 or lane_bias + upper + threat_upper > 32767:
                raise ValueError('network exceeds Altair integer bounds')


def expand_king512(data, threat_data=b''):
    words = memoryview(data).cast('h')
    head_start = (KING512_FT_ROWS + 1) * KING512_WIDTH
    if threat_data:
        bias_start = head_start - KING512_WIDTH
        check_threat512_accumulators(words[:bias_start], words[bias_start:head_start],
                                     memoryview(threat_data).cast('h'))
    elif max(map(abs, words[:head_start])) * 33 > 32767:
        raise ValueError('network exceeds Altair integer bounds')
    for bucket in range(KING512_BUCKETS):
        head = words[head_start + bucket:-KING512_BUCKETS:KING512_BUCKETS]
        if max(map(abs, head)) > 128:
            raise ValueError('network exceeds Altair integer bounds')
        positive = sum(weight for weight in head if weight > 0)
        negative = sum(weight for weight in head if weight < 0)
        dot = (positive - negative) * 255**2
        bias = words[-KING512_BUCKETS + bucket]
        scaled = max(abs(255 * positive + bias), abs(255 * negative + bias)) * 400
        if max(dot, scaled) >= 2**31:
            raise ValueError('network exceeds Altair integer bounds')

    # Keep the square index unchanged at runtime by including both orientations.
    stride = 2 * KING512_WIDTH
    weights = memoryview(data)[:KING512_FT_ROWS * stride]
    reflected = b''.join(weights[(i ^ 7) * stride:((i ^ 7) + 1) * stride]
                         for i in range(KING512_FT_ROWS))
    return b''.join((weights, reflected, memoryview(data)[len(weights):], threat_data))


def prepare(data):
    if sys.byteorder != 'little':
        raise ValueError('Altair networks require a little-endian host')
    if len(data) in (CERES_BYTES, CERES_BYTES + 48):
        return 'Ceres1024', None, data
    if len(data) == KING512_BYTES:
        return 'King512', KING512_WIDTH, expand_king512(data)
    if len(data) == KING512_BYTES + THREAT512_BYTES:
        base = memoryview(data)[:KING512_BYTES]
        threats = memoryview(data)[KING512_BYTES:]
        return 'Threat512', KING512_WIDTH, expand_king512(base, threats)

    for layout, stride, maximum in [('Dual', 771, 1024), ('Quad', 773, 512)]:
        width, remainder = divmod(len(data) - 2, stride * 2)
        if remainder or width % 16 or not 16 <= width <= maximum:
            continue
        name = layout + str(width)
        if layout == 'Quad':
            data = expand_quad(data, width)
            width *= 2
        words = memoryview(data).cast('h')
        heads = words[769 * width:-1]
        # Keep SIMD products and the scaled score within the engine's ranges.
        bound = sum(map(abs, heads)) * 255**2
        if (max(map(abs, words[:769 * width])) * 33 > 32767 or
                max(map(abs, heads)) > 128 or bound >= 2**31 or
                (bound // 255 + abs(words[-1])) * 400 >= 2**31):
            raise ValueError('network exceeds Altair integer bounds')
        return name, width, data
    raise ValueError(f'unsupported network layout ({len(data)} bytes)')


def main():
    path = Path(os.environ['EVALFILE'])
    if path.stat().st_size > CERES_BYTES + 48:
        raise ValueError('network is larger than supported Altair layouts')
    raw = path.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()[:8].upper()
    name, width, payload = prepare(raw)
    print(f'Embedding {name} {digest}', flush=True)
    folder = Path(sys.argv[1])
    if not re.fullmatch(r'build/[a-zA-Z0-9_.-]+', folder.as_posix()) or folder.name == '..':
        raise ValueError('unsupported build directory')
    folder.mkdir(parents=True, exist_ok=True)
    network = folder / 'net.bin'
    network.write_bytes(payload)
    defines = [f'#define ALTAIR_EVALFILE "{network.as_posix()}"',
               f'#define ALTAIR_NETWORK_ID "{name} {digest}"']
    if name in ('King512', 'Threat512'):
        defines.append('#define ALTAIR_KING512')
    elif width:
        defines.append(f'#define ALTAIR_DUAL_WIDTH {width}')
    if name == 'Threat512':
        defines.append('#define ALTAIR_THREAT512')
    (folder / 'network.h').write_text('\n'.join(defines) + '\n', encoding='ascii')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        sys.exit(f'EVALFILE: {error}')
