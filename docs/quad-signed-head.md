# Exact signed-byte heads on ARM i8mm

The engine loads the original network bytes and uses the existing byte kernel
when all output coefficients fit in signed bytes. When a Quad512 head contains
a coefficient of +128, the loader tries two groups with opposite sign rules.
This applies only to ARM builds with i8mm. Other layouts use the existing
word path whenever ordinary byte packing fails.

For canonical file order `[us, them, mirrored us, mirrored them]`, the first
16 channels store coefficients with signs `[+, −, +, −]`, and the remaining
496 use `[−, +, −, +]`. A channel requiring the first sign pattern comes first,
in increasing original index. The loader fills the rest of the 16-channel block
with increasing indices that have no ±128 coefficient. The remaining channels
retain their relative order. Both views share the same permutation.

The loader requires every coefficient magnitude to be at most 128, at most
16 exceptional channels, compatible polarities across all four heads, and
enough nonextreme channels for padding. It checks these conditions before
permuting any loaded word. If they fail, the original word evaluator uses the
original layout. On success, the loader permutes feature rows, feature bias
and word heads together. The bias scalar and all uploaded bytes retain their
original representation.

The byte evaluator squares clipped accumulator activations, computes the two
groups separately with USDOT and subtracts the group whose coefficients were
stored negated. Signed 32-bit SIMD lanes cover at most 128 terms per slice
and 256 terms when two perspectives are combined. The reduction widens to
64 bits before combining view totals. Native word weights remain available
to the scalar evaluator and match the permuted accumulator layout.

Run `python3 tests/quad_signed_head_test.py` to test the loader on byte-fit
weights, incompatible and oversized groups, and positive and negative extremes.
The loader fixtures also check deterministic ordering, the feature and bias
permutation, and dot-product equality. Evaluation and search parity use the
certified native Quad512 network and the standard engine suites.
