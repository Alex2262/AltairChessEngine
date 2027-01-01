"""Embed the OpenBench network for this build in a private build directory."""
import hashlib
import math
import os
from pathlib import Path
import re
import sys


CERES_BYTES = 2 * (3857 * 1024 + 8)
FP32_MAGIC = b'ALTQF32\0'
FP32_BYTES = len(FP32_MAGIC) + 4 * (773 * 512 + 1)
Q16_MAGIC = b'ALTQQ16\0'
Q16_BYTES = len(Q16_MAGIC) + 4 * (773 * 512 + 1)


def prepare(data):
    if sys.byteorder != 'little':
        raise ValueError('Altair networks require a little-endian host')
    if data.startswith(Q16_MAGIC):
        if len(data) != Q16_BYTES:
            raise ValueError('wrong Quad512Q16 file size')
        payload = data[len(Q16_MAGIC):]
        if any(abs(x) > 2 * 65536 for x in memoryview(payload).cast('i')):
            raise ValueError('Quad512Q16 parameters must be within [-2, 2]')
        return 'Quad512Q16', 512, payload
    if data.startswith(FP32_MAGIC):
        if len(data) != FP32_BYTES:
            raise ValueError('wrong Quad512FP32 file size')
        payload = data[len(FP32_MAGIC):]
        if any(not math.isfinite(x) or abs(x) > 2 for x in memoryview(payload).cast('f')):
            raise ValueError('Quad512FP32 parameters must be finite and within [-2, 2]')
        return 'Quad512FP32', 512, payload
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
    if width:
        kind = 'QUAD' if name.startswith('Quad') else 'DUAL'
        defines.append(f'#define ALTAIR_{kind}_WIDTH {width}')
        if name == 'Quad512FP32':
            defines.append('#define ALTAIR_QUAD_FP32 1')
        if name == 'Quad512Q16':
            defines.append('#define ALTAIR_QUAD_Q16 1')
    (folder / 'network.h').write_text('\n'.join(defines) + '\n', encoding='ascii')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        sys.exit(f'EVALFILE: {error}')
