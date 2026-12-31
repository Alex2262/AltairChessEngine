"""Compare Threat512 to compact-file evaluation across move and null histories."""
import hashlib
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from king512_test import HEAD, LANES, ROOT, WIDTH, fixture as king_fixture, prepare, score


THREATS = 5 * 64 * WIDTH


def fixture():
    raw = king_fixture()
    base_end = len(raw)
    raw.extend(bytes(2 * THREATS))
    for row in range(5 * 64):
        for lane in LANES:
            weight = (row * 23 + lane * 17) % 117 - 74
            struct.pack_into("<h", raw, base_end + 2 * (row * WIDTH + lane), weight)
    return raw


def check_packer(raw):
    king_end = len(raw) - 2 * THREATS
    name, width, expanded = prepare(raw)
    assert (name, width) == ("Threat512", WIDTH)
    assert expanded == prepare(raw[:king_end])[2] + raw[king_end:]

    boundary = bytearray(raw)
    # The largest magnitude in the base feature weights and bias is 157.
    struct.pack_into("<h", boundary, king_end, (32767 - 33 * 157) // 15)
    prepare(boundary)
    struct.pack_into("<h", boundary, king_end, (32767 - 33 * 157) // 15 + 1)
    bad_head = bytearray(raw)
    struct.pack_into("<h", bad_head, HEAD * 2, 129)
    for bad in (boundary, bad_head, raw[:-1], raw + b"\0\0"):
        try:
            prepare(bad)
        except ValueError:
            continue
        raise AssertionError("Accepted an unsafe or malformed Threat512 network")


def cases():
    d5 = [("N", 4, 3)]
    double_attack = "3k4/8/2p1p3/3N4/8/8/8/3K4"
    mirror_king = "3k4/8/2p1p3/3N4/8/8/8/4K3"
    both_mirrored = "4k3/8/2p1p3/3N4/8/8/8/4K3"
    yield "position " + double_attack + " w - - 0 1", double_attack + " w", d5
    yield "null", double_attack + " b", []
    yield "undo", double_attack + " w", d5
    yield "move d1e1\nmove d8e8", both_mirrored + " w", d5
    yield "undo", mirror_king + " b", []
    yield "undo", double_attack + " w", d5

    for board in ("4k3/8/8/8/3n4/2P1P3/8/3K4", "3k4/8/8/8/3n4/2P1P3/8/3K4"):
        yield "position " + board + " b - - 0 1", board + " b", [("n", 3, 3)]

    blocked = "r2k4/8/N7/8/R7/8/8/3K4"
    yield "position " + blocked + " w - - 0 1", blocked + " w", [("N", 5, 0)]
    yield "null", blocked + " b", []
    yield "undo", blocked + " w", [("N", 5, 0)]

    capture = "3k4/8/8/r2r4/3Q4/8/8/3K4"
    yield "position " + capture + " w - - 0 1", capture + " w", [("Q", 3, 3)]
    # The king is attacked too, and has no threat feature.
    yield "move d4d5", "3k4/8/8/r2Q4/8/8/8/3K4 b", [("r", 4, 0)]
    yield "undo", capture + " w", [("Q", 3, 3)]

    two_rows = "3k4/8/8/3rn3/3Q4/8/8/3K4"
    yield "position " + two_rows + " w - - 0 1", two_rows + " w", [("Q", 3, 3)]
    yield "move d1c1", "3k4/8/8/3rn3/3Q4/8/8/2K5 b", [("r", 4, 3), ("n", 4, 4)]
    yield "undo", two_rows + " w", [("Q", 3, 3)]

    for board, victims in (
        ("8/8/8/8/3P4/2k5/8/K7", [("P", 3, 3)]),
        ("3kr3/8/1b6/8/3NQ3/8/8/3K4", [("N", 3, 3), ("Q", 3, 4)]),
        ("3k4/8/8/2brn3/3Q4/8/8/3K4", [("Q", 3, 3)]),
        ("3k4/8/n7/8/1B6/8/8/3K4", [("B", 3, 1)]),
        ("3kr3/8/8/8/8/8/8/4K3", []),
    ):
        yield "position " + board + " w - - 0 1", board + " w", victims
    three_rows = "3k4/8/8/2brn3/3Q4/8/8/3K4"
    yield "position " + three_rows + " b - - 0 1", three_rows + " b", [("b", 4, 2), ("r", 4, 3), ("n", 4, 4)]


def run(directory, raw, positions):
    network = directory / "threat512.bin"
    network.write_bytes(raw)
    driver = directory / directory.name
    build = Path("build") / directory.name
    try:
        subprocess.run(["make", "prepare", f"EXE={driver}", f"EVALFILE={network}",
                        f"PYTHON={sys.executable}"], cwd=ROOT, check=True,
                       stdout=subprocess.PIPE, text=True)
        header = (ROOT / build / "network.h").read_text()
        digest = hashlib.sha256(raw).hexdigest()[:8].upper()
        assert f'#define ALTAIR_NETWORK_ID "Threat512 {digest}"' in header
        assert '#define ALTAIR_KING512\n#define ALTAIR_THREAT512' in header
        cxx = shlex.split(os.environ.get("CXX", "clang++"))
        subprocess.run(cxx + ["-O3", "-march=native", "-std=c++20", "-Isrc",
                              "-include", str(build / "network.h"), "tests/threat512_driver.cpp",
                              "src/position.cpp", "src/move.cpp", "src/bitboard.cpp",
                              "src/useful.cpp", "src/nnue.cpp", "-o", str(driver)], cwd=ROOT, check=True)
        commands = "".join(f"{command}\neval\n" for command, _, _ in positions)
        result = subprocess.run([str(driver)], input=commands, text=True, check=True, stdout=subprocess.PIPE)
    finally:
        shutil.rmtree(ROOT / build, ignore_errors=True)
    return [int(line) for line in result.stdout.splitlines()]


def main():
    raw = fixture()
    check_packer(raw)
    positions = list(cases())
    with tempfile.TemporaryDirectory(prefix="threat512-test-") as directory:
        actual = run(Path(directory).resolve(), raw, positions)
    expected = [score(raw, fen, victims) for _, fen, victims in positions]
    assert actual == expected, list(zip(positions, actual, expected))
    zero = raw[:-2 * THREATS] + bytes(2 * THREATS)
    base = [score(zero, fen) for _, fen, _ in positions]
    assert all((a != b) == bool(victims) for a, b, (_, _, victims) in zip(actual, base, positions))
    with tempfile.TemporaryDirectory(prefix="threat512-zero-") as directory:
        assert run(Path(directory).resolve(), zero, positions) == base
    # An int16 head weight of +128 is valid and disables ARM's int8 output path.
    wide_head = bytearray(raw)
    struct.pack_into("<h", wide_head, HEAD * 2, 128)
    with tempfile.TemporaryDirectory(prefix="threat512-wide-head-") as directory:
        assert run(Path(directory).resolve(), wide_head, positions) == [
            score(wide_head, fen, victims) for _, fen, victims in positions
        ]
    print(f"Threat512 passed {len(positions)} raw scores each with nonzero threats, zero threats, and a wide head, plus four rejections.")


if __name__ == "__main__":
    main()
