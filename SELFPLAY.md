# Standalone self-play

Build from the checkout root. The generator uses the same engine sources, flags and embedded network as the UCI build. It runs without a server or opening book.

```sh
make selfplay
mkdir -p games
./selfplay games/part00 123456 0 1 1000 256
```

To use a different teacher, run `make selfplay EVALFILE=weights.bin` with that network. Choose another prefix for its output.

The six arguments are **output prefix, seed, first game ID, stride, soft nodes per move, attempts**. The node budget accepts 100–20,000. Each attempt starts from a random standard or double Fischer random opening. A separate 10,000-node search rejects unbalanced openings before actual play, so some attempts yield no positions.

Use one process per CPU worker. For four processes, keep the same seed, give each a unique prefix, use first IDs 0, 1, 2 and 3, and set every stride to 4. Resume each sequence at `first + attempts * stride` with a fresh prefix. Each process prints counts when finished. Keep both output files, the seed, the ID range and the exact engine and network versions.

The two little-endian trace files have no header. Their packed layouts are in [tools/selfplay.cpp](tools/selfplay.cpp).

- `.games` holds one 131-byte record per attempt. For an accepted game, `wdl` is 0 for a White loss, 1 for a draw and 2 for a White win. Its `offset` is an index into the root records, and `roots` is the number of records for that game.
- `.roots` holds 51-byte position records. The score is from the side to move. Select accepted games with `(flags & 31) == 0` on each root for quiet training positions. This excludes checks, captures, en passant, promotions and adjudicated final moves. The revisit bit is retained.

These are raw traces. To create a packed board v2 shard, write the board, side to move, game WDL and White-relative score for each selected record. Negate the score when Black moves. Split whole games before assigning training and validation rows.
