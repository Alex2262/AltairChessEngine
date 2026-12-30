// Stockfish board import and initialization. No Stockfish search.
#include "../src/sf_adapter.cpp"
#include "../vendor/stockfish/src/attacks.cpp"
#include "../vendor/stockfish/src/bitboard.cpp"
#if defined(_WIN32)
#include <sf19_position.inc>
#else
#include "../vendor/stockfish/src/position.cpp"
#endif
#include "../vendor/stockfish/src/misc.cpp"
#include "../vendor/stockfish/src/memory.cpp"
