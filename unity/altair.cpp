// Build Altair together so the compiler parses its search headers once.
// The SF_OB entry point disables data generation.
// libstdc++ <random> needs the x86 vector types at global scope.
// Load them before Altair's simd.h includes them inside namespace SIMD.
#if defined(__x86_64__)
#include <immintrin.h>
#endif
#include "../src/bitboard.cpp"
#include "../src/nnue.cpp"
#include "../src/position.cpp"
#include "../src/move.cpp"
#include "../src/move_ordering.cpp"
#include "../src/see.cpp"
#include "../src/useful.cpp"
#include "../src/evaluation_classic.cpp"
#include "../src/timeman.cpp"
#include "../src/search.cpp"
#include "../src/bench.cpp"
#include "../src/perft.cpp"
#include "../src/uci.cpp"
#include "../src/main.cpp"
