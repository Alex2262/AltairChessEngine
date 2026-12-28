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

Use a separate branch for other feature mappings, readouts or quantization. The [standalone generator](SELFPLAY.md) also accepts EVALFILE.
