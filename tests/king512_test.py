"""Build King512 and compare raw UCI scores to a compact-file reference."""
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from build_nnue import prepare


WIDTH = 512
HEAD = (8 * 768 + 1) * WIDTH
BIAS = HEAD + 2 * WIDTH * 8
LANES = (0, 17, 511)
PIECES = "PNBRQKpnbrqk"


def fixture():
    raw = bytearray(2 * (BIAS + 8))
    for bucket in range(8):
        for piece in range(12):
            for square in range(64):
                for lane in LANES:
                    word = ((bucket * 12 + piece) * 64 + square) * WIDTH + lane
                    weight = (bucket * 17 + piece * 19 + square * 23 + lane * 29) % 61 - 14
                    struct.pack_into("<h", raw, 2 * word, weight)
    for lane, bias in zip(LANES, (61, -23, 157)):
        struct.pack_into("<h", raw, 2 * (8 * 768 * WIDTH + lane), bias)
    for bucket in range(8):
        for lane in LANES:
            struct.pack_into("<h", raw, 2 * (HEAD + lane * 8 + bucket), 49 - 11 * bucket - lane % 41)
            struct.pack_into("<h", raw, 2 * (HEAD + (WIDTH + lane) * 8 + bucket), -31 + 7 * bucket + lane % 31)
        struct.pack_into("<h", raw, 2 * (BIAS + bucket), 127 * bucket - 409)
    return raw


def check_rejections(raw):
    bad_layouts = [
        (0, [994]),
        (HEAD, [-129]),
        (HEAD, [128] * 200),
        (HEAD, [-128, 128] * 150),
    ]
    for start, values in bad_layouts:
        bad = bytearray(raw)
        stride = 8 if start == HEAD else 1
        for index, value in enumerate(values):
            struct.pack_into("<h", bad, 2 * (start + index * stride), value)
        try:
            prepare(bad)
        except ValueError as error:
            assert "integer bounds" in str(error)
        else:
            raise AssertionError(f"Accepted unsafe King512 weights at word {start}")


def score(raw, fen, victims=()):
    def word(index):
        return struct.unpack_from("<h", raw, 2 * index)[0]

    def truncate(numerator, denominator):
        return (1 if numerator >= 0 else -1) * (abs(numerator) // denominator)

    placement, mover, *_ = fen.split()
    pieces = []
    for rank, row in enumerate(reversed(placement.split("/"))):
        file = 0
        for character in row:
            if character.isdigit():
                file += int(character)
            else:
                pieces.append((character, rank, file))
                file += 1

    output = (len(pieces) - 2) // 4
    dot = 0
    for view, color in enumerate((mover, "b" if mover == "w" else "w")):
        white = color == "w"
        king_rank, king_file = next((r, f) for p, r, f in pieces if p == ("K" if white else "k"))
        rank = king_rank if white else 7 - king_rank
        file = min(king_file, 7 - king_file)
        bucket = ((0, 1, 2, 3), (4, 4, 5, 5), (6, 6, 7, 7))[min(rank, 2)][file]
        for lane in LANES:
            value = word(8 * 768 * WIDTH + lane)
            for piece, r, f in pieces:
                square = 8 * (r if white else 7 - r) + (f if king_file < 4 else 7 - f)
                plane = PIECES.index(piece if white else piece.swapcase())
                value += word(((bucket * 12 + plane) * 64 + square) * WIDTH + lane)
            if view == 0:
                for victim, r, f in victims:
                    square = 8 * (r if white else 7 - r) + (f if king_file < 4 else 7 - f)
                    plane = PIECES.index(victim.upper())
                    value += word(BIAS + 8 + (plane * 64 + square) * WIDTH + lane)
            dot += min(255, max(0, value)) ** 2 * word(HEAD + (view * WIDTH + lane) * 8 + output)
    return truncate((truncate(dot, 255) + word(BIAS + output)) * 400, 255 * 64)


def fen(pieces, mover):
    board = ["."] * 64
    for square, piece in pieces.items():
        board[square] = piece
    rows = ["".join(board[8 * rank:8 * (rank + 1)]) for rank in reversed(range(8))]
    for count in reversed(range(1, 9)):
        rows = [row.replace("." * count, str(count)) for row in rows]
    return "/".join(rows) + f" {mover} - - 0 1"


def cases():
    for color, king, opponent in (("w", "K", "k"), ("b", "k", "K")):
        for square in range(64):
            other = 63 if square < 32 else 0
            board = {9: "P", 22: "N", 40: "b", 54: "p"}
            board.update({square: king, other: opponent})
            for mover in (color, "b" if color == "w" else "w"):
                position = fen(board, mover)
                yield position, position

    # Exercise every head, with asymmetric material in the intermediate buckets.
    board = {4: "K", 60: "k"}
    extra = {i: p for i, p in enumerate("RNBQ.BNRPPPPPPPp" + "." * 32 + "pppppppprnbq.bnr")
             if p != "."}
    for index, (square, piece) in enumerate(extra.items(), 1):
        board[square] = piece
        if index % 4 == 0 or index == len(extra):
            position = fen(board, "w")
            yield position, position

    # Crossing d/e keeps the folded king bucket and changes the orientation.
    # Revisit both sides of the refresh cache and exercise capture updates.
    start = "4k3/1p6/8/8/3K4/5P2/8/8 w - - 0 1"
    moves = [
        ("d4e4", "4k3/1p6/8/8/4K3/5P2/8/8 b - - 0 1"),
        ("e8d8", "3k4/1p6/8/8/4K3/5P2/8/8 w - - 0 2"),
        ("e4d4", "3k4/1p6/8/8/3K4/5P2/8/8 b - - 0 2"),
        ("d8e8", start),
    ]
    command = start + " moves"
    for move, expected in moves:
        command += " " + move
        yield command, expected
    yield ("3k4/8/8/8/3Kp3/5P2/8/8 w - - 0 1 moves d4e4",
           "3k4/8/8/8/4K3/5P2/8/8 b - - 0 1")
    yield ("3k4/8/8/8/4K3/5P2/8/8 w - - 0 1 moves f3f4",
           "3k4/8/8/8/4KP2/8/8/8 b - - 0 1")


def main():
    raw = fixture()
    check_rejections(raw)
    with tempfile.TemporaryDirectory(prefix="king512-test-") as directory:
        directory = Path(directory).resolve()
        network = directory / "king512.bin"
        network.write_bytes(raw)
        exe = directory / directory.name
        try:
            subprocess.run(["make", "-j2", f"EXE={exe}", f"EVALFILE={network}",
                            f"PYTHON={sys.executable}"], cwd=ROOT, check=True)
            positions = list(cases())
            commands = "".join(f"position fen {before}\nevaluate\n" for before, _ in positions)
            result = subprocess.run([str(exe)], input="uci\n" + commands + "quit\n",
                                    text=True, capture_output=True, check=True)
        finally:
            shutil.rmtree(ROOT / "build" / directory.name, ignore_errors=True)
    digest = hashlib.sha256(raw).hexdigest()[:8].upper()
    assert f"info string NNUE King512 {digest}" in result.stdout.splitlines()
    scores = [int(line) for line in result.stdout.splitlines() if line.lstrip("-").isdigit()]
    assert len(scores) == len(positions), result.stdout
    for actual, (command, expected_fen) in zip(scores, positions):
        expected = score(raw, expected_fen)
        assert actual == expected, (command, actual, expected)
    print(f"King512 passed {len(positions)} raw scores and four integer-bound rejections.")


if __name__ == "__main__":
    main()
