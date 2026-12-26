"""Embed the OpenBench network for this build in a private build directory."""
import hashlib
import os
from pathlib import Path
import re
import sys


CERES_BYTES = 2 * (3857 * 1024 + 8)


def expand_quad(data, width):
    # Pair the usual perspective with its file-reflected view in every row.
    stride = 2 * width
    rows = [data[i:i + stride] for i in range(0, len(data) - 2, stride)]
    features = b''.join(rows[i] + rows[i ^ 7] for i in range(768))
    # Compact order is mover, opponent, mirrored mover, mirrored opponent.
    heads = b''.join(rows[769 + i] for i in (0, 2, 1, 3))
    return features + rows[768] * 2 + heads + data[-2:]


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
    if width:
        defines.append(f'#define ALTAIR_DUAL_WIDTH {width}')
    (folder / 'network.h').write_text('\n'.join(defines) + '\n', encoding='ascii')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        sys.exit(f'EVALFILE: {error}')
