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
- A horizontal Quad through width 512 stores four output rows in mover, opponent, reflected mover, reflected opponent order. The engine keeps one feature table and updates both file orientations for both players. An already expanded Dual file works directly through the Dual kernels.

Pass the original signed 16-bit Quad file as `EVALFILE`. If the head weights fit signed bytes, the build first tries storing all feature weights directly as signed bytes (step 1). It then tries step 3, which requires every feature weight to be divisible by 3 with a quotient in `[-128, 127]`.

If neither uniform format fits a Quad512 network, the build tries a mixed format with 256 step-1 channels and 256 step-3 channels. Each channel must fit its assigned step across all 768 feature rows. Channels that fit only one step go into that group first. Channels that fit both fill the remaining step-1 slots in original index order, then fill the step-3 slots. Within each group the channels retain their relative order. The builder applies the same permutation to the feature biases and all four output weight vectors.

All other valid networks keep their original 16-bit feature rows. The generated `build/<EXE>/network.h` identifies packed features with `ALTAIR_QUAD_BYTE_FEATURES` and adds `ALTAIR_QUAD_MIXED_FEATURES` for the mixed segment boundary. Packing preserves the decoded weights, word-sized biases and accumulators, and the identity derived from the original upload. Workers need only the original `EVALFILE`.

Run `python3 -IB tests/quad_test.py` to check native integer parity. Add `--portable` to check baseline NEON on Arm or `--scalar` to check the scalar evaluator. Add `--packing-only` to check file conversion without compiling.

Use a separate branch for other feature mappings, readouts or quantization. The [standalone generator](SELFPLAY.md) also accepts EVALFILE.
