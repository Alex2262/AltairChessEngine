"""Verify and stage the Stockfish network without requiring a Unix shell."""

import hashlib
from pathlib import Path
import sys


source, expected_sha, destination = sys.argv[1:]
data = Path(source).read_bytes()
if hashlib.sha256(data).hexdigest() != expected_sha:
    sys.exit("Wrong Stockfish 19 network")

output = Path(destination)
output.parent.mkdir(parents=True, exist_ok=True)
output.write_bytes(data)

# COFF resolves symbols even in unused functions before dropping their
# sections. Leave the SF search, UCI and tablebase entry points out of
# the Windows evaluation build. Never modify the upstream source on disk.
text = Path("vendor/stockfish/src/position.cpp").read_text(encoding="utf-8")
for declaration in (
    "std::ostream& operator<<(",
    "string Position::fen(",
    "bool Position::pseudo_legal(",
    "void Position::do_move(",
    "bool Position::is_draw(",
    "std::optional<PositionSetError> Position::flip(",
):
    start = text.index("\n" + declaration)
    end = text.index("\n}", start) + 2
    text = text[:start] + text[end:]
output.with_name("sf19_position.inc").write_text(text, encoding="utf-8")
