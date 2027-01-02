"""Embed the OpenBench network for this build in a private build directory."""
import hashlib
import os
from pathlib import Path
import re
import sys


CERES_BYTES = 2 * (3857 * 1024 + 8)
MIXED_STEP1_LANES = 256


def pack_mixed_quad512(words):
    """Pack compatible columns in two stable, contiguous groups."""
    width = 512
    feature_end = 768 * width
    fine_only, coarse_only, either = [], [], []
    for channel in range(width):
        column = words[channel:feature_end:width]
        fine = all(-128 <= x <= 127 for x in column)
        coarse = all(-384 <= x <= 381 and x % 3 == 0 for x in column)
        if not fine and not coarse:
            return None
        if fine and coarse:
            either.append(channel)
        elif fine:
            fine_only.append(channel)
        else:
            coarse_only.append(channel)

    needed = MIXED_STEP1_LANES - len(fine_only)
    if not 0 <= needed <= len(either):
        return None
    fine_order = sorted(fine_only + either[:needed])
    coarse_order = sorted(coarse_only + either[needed:])
    payload = bytearray()
    for offset in range(0, feature_end, width):
        payload.extend(words[offset + i] & 255 for i in fine_order)
        payload.extend((words[offset + i] // 3) & 255 for i in coarse_order)
    order = fine_order + coarse_order
    tail = bytearray()
    for offset in range(feature_end, len(words) - 1, width):
        for channel in order:
            tail.extend(words[offset + channel].to_bytes(2, 'little', signed=True))
    return bytes(payload + tail) + words[-1].to_bytes(2, 'little', signed=True)


def prepare(data):
    if sys.byteorder != 'little':
        raise ValueError('Altair networks require a little-endian host')
    if len(data) in (CERES_BYTES, CERES_BYTES + 48):
        return 'Ceres1024', None, data

    for layout, stride, maximum in [('Dual', 771, 1024), ('Quad', 773, 512)]:
        width, remainder = divmod(len(data) - 2, stride * 2)
        if remainder or width % 16 or not 16 <= width <= maximum:
            continue
        name = layout + str(width)
        words = memoryview(data).cast('h')
        heads = words[769 * width:-1]
        # A Quad SIMD lane covers at most 256 terms. The evaluator
        # widens before reducing lanes and before the final scaling.
        dot = sum(map(abs, heads)) * 255**2
        scaled = (dot // 255 + abs(words[-1])) * 400
        if layout == 'Quad':
            lane = (width // 2) * max(map(abs, heads)) * 255**2
            exceeds_output_bounds = (lane >= 2**31 or dot >= 2**63 or
                                     dot // 255 >= 2**31 or scaled >= 2**63 or
                                     scaled // (255 * 64) >= 2**31)
        else:
            exceeds_output_bounds = dot >= 2**31 or scaled >= 2**31
        if (max(map(abs, words[:769 * width])) * 33 > 32767 or
                max(map(abs, heads)) > 128 or exceeds_output_bounds):
            raise ValueError('network exceeds Altair integer bounds')
        return name, width, data
    raise ValueError(f'unsupported network layout ({len(data)} bytes)')


def pack_quad_features(name, width, data):
    """Return the feature mode (zero for words) and the exact embedded payload."""
    if not name.startswith('Quad'):
        return 0, data
    words = memoryview(data).cast('h')
    feature_end = 768 * width
    features = words[:feature_end]
    heads = words[feature_end + width:-1]
    if any(not -128 <= x <= 127 for x in heads):
        return 0, data
    if all(-128 <= x <= 127 for x in features):
        step = 1
    elif all(-384 <= x <= 381 and x % 3 == 0 for x in features):
        step = 3
    else:
        if width == 512:
            packed = pack_mixed_quad512(words)
            if packed is not None:
                return 'mixed', packed
        return 0, data
    packed = bytes((x // step) & 255 for x in features)
    return step, packed + data[2 * feature_end:]


def main():
    path = Path(os.environ['EVALFILE'])
    if path.stat().st_size > CERES_BYTES + 48:
        raise ValueError('network is larger than supported Altair layouts')
    raw = path.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()[:8].upper()
    name, width, data = prepare(raw)
    feature_step, payload = pack_quad_features(name, width, data)
    print(f'Embedding {name} {digest}', flush=True)
    folder = Path(sys.argv[1])
    if not re.fullmatch(r'build/[a-zA-Z0-9_.-]+', folder.as_posix()) or folder.name == '..':
        raise ValueError('unsupported build directory')
    folder.mkdir(parents=True, exist_ok=True)
    network = folder / 'net.bin'
    network.write_bytes(payload)
    defines = [f'#define ALTAIR_EVALFILE "{network.as_posix()}"',
               f'#define ALTAIR_NETWORK_ID "{name} {digest}"']
    if width:
        kind = 'QUAD' if name.startswith('Quad') else 'DUAL'
        defines.append(f'#define ALTAIR_{kind}_WIDTH {width}')
    if feature_step == 'mixed':
        defines.append('#define ALTAIR_QUAD_BYTE_FEATURES 1')
        defines.append(f'#define ALTAIR_QUAD_MIXED_FEATURES {MIXED_STEP1_LANES}')
    elif feature_step:
        defines.append(f'#define ALTAIR_QUAD_BYTE_FEATURES {feature_step}')
    (folder / 'network.h').write_text('\n'.join(defines) + '\n', encoding='ascii')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        sys.exit(f'EVALFILE: {error}')
