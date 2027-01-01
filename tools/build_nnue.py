"""Embed the OpenBench network for this build in a private build directory."""
from array import array
import hashlib
import os
from pathlib import Path
import re
import sys


CERES_BYTES = 2 * (3857 * 1024 + 8)
Q12_MAGIC = b'ALQ64Q12'
Q12_TABLE_END = len(Q12_MAGIC) + 768 * 64
Q12_BYTES = Q12_TABLE_END + 2 * (64 + 4 * 64 + 1 + 64)


def prepare(data):
    if sys.byteorder != 'little':
        raise ValueError('Altair networks require a little-endian host')
    if len(data) in (CERES_BYTES, CERES_BYTES + 48):
        return 'Ceres1024', None, data
    if len(data) == Q12_BYTES:
        if not data.startswith(Q12_MAGIC):
            raise ValueError('invalid Quad64Q12 magic')
        tail = memoryview(data)[Q12_TABLE_END:].cast('h')
        # Bias is added in int32 after scaling. The 256 clipped head terms
        # total at most 256 * 128 * 255**2, even with identical signs.
        if min(tail[-64:]) <= 0 or max(map(abs, tail[64:320])) > 128:
            raise ValueError('network exceeds Quad64Q12 integer bounds')
        rows = memoryview(data)[len(Q12_MAGIC):Q12_TABLE_END].cast('b')
        return 'Quad64Q12', 64, array('h', rows).tobytes() + tail[:-64].tobytes()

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
    if name == 'Quad64Q12':
        scales = memoryview(raw).cast('h')[-width:]
        defines.append('#define ALTAIR_QUAD_Q12 ' + ','.join(map(str, scales)))
    (folder / 'network.h').write_text('\n'.join(defines) + '\n', encoding='ascii')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        sys.exit(f'EVALFILE: {error}')
