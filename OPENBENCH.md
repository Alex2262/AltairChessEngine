# Testing Altair networks

Use `development` as the shared source revision. For a change to the evaluation code, branch from it. To compare two sets of compatible weights, select the same revision on both sides and upload each network to OpenBench. Leave the network field empty for bundled Ceres.

OpenBench passes the file to Make. It can have any filename. Build and run the bench once for each engine and network pairing.

```sh
make -j EXE=AltairTest EVALFILE=/path/to/weights.bin
./AltairTest bench
```

Enter the final node count in that side's **Bench** field. Autofill uses the commit message, which describes the bundled network. A worker downloads, builds and caches the selected engine and network together. Its UCI identification includes the uploaded file's SHA-256 prefix. Builds with an external network need Python 3.8+ on the worker and use only the standard library.

## Weights

Altair uses one evaluator, specialized when compiled. These headerless files contain little-endian signed 16-bit values with QA 255, QB 64 and output scale 400. File size identifies the layout, so use only compatible exports.

- Bundled Ceres layout uses width 1024, five king input buckets and eight output buckets. Both 7,899,152-byte payloads and 7,899,200-byte padded files are accepted.
- Dual uses a 768 × W feature matrix, W biases, mover and opponent output rows, then one output bias. W is a multiple of 16 through 1024.
- A horizontal Quad through width 512 stores four output rows in mover, opponent, reflected mover, reflected opponent order. The build expands it into the same Dual layout at twice the width. An already expanded Dual file works directly.
- King512 uses an unpadded 6,308,880-byte file. It stores an 8 × 768 × 512 feature matrix, 512 feature biases, a 2 × 512 × 8 output matrix in mover and opponent order, and eight output biases. Features are relative to the perspective color, with ranks flipped for Black and files reflected when the perspective king is on files e through h. After folding, rank 1 uses one bucket per file, rank 2 uses two buckets of two files each, and ranks 3 through 8 share two buckets of two files each. The output bucket is (total pieces − 2) / 4 rounded down. The build expands the reflected feature rows for direct indexing and separate refresh caches.
- Threat512 appends 327,680 bytes to the compact King512 weights. Each signed 16-bit row adds 512 values to the mover before activation when the opponent attacks a friendly non-king piece. The row index is the piece type (pawn through queen) times 64 plus the mover-oriented square, with the same file reflection as King512. Each victim counts once, including when several attackers cover its square. These additions never enter the stored accumulator.

Run `python3 tests/threat512_test.py` to exercise the new features, zero-weight control, move history and null moves. Run `python3 tests/king512_test.py` to check the King512 build and raw UCI scores with synthetic weights. Use a separate branch for other feature mappings, readouts or quantization. The [standalone generator](SELFPLAY.md) also accepts EVALFILE.
