// Link with position, move, bitboard, useful and nnue.
#include "position.h"
#include <iostream>
#include <string>

int main() {
    Position p, reference;
    int failed = 0, cases = 0;
    auto check = [&](const std::string& uci, const char* stage, const std::string& expected) {
        reference.set_fen(expected);
        std::string errors;
        if (p.hash_key != reference.hash_key) errors += " full";
        if (p.pawn_hash_key != reference.pawn_hash_key) errors += " pawn";
        if (p.np_hash_key != reference.np_hash_key) errors += " nonpawn";
        if (p.major_hash_key != reference.major_hash_key) errors += " major";
        if (p.minor_hash_key != reference.minor_hash_key) errors += " minor";
        if (!errors.empty()) {
            ++failed;
            std::cerr << uci << ' ' << stage << " mismatch:" << errors << '\n';
        }
    };

    for (bool white : {true, false}) {
        const std::string before = white ? "1r5k/P7/8/8/8/8/8/7K w - - 0 1"
                                         : "7k/8/8/8/8/8/p7/1R5K b - - 0 1";
        for (bool capture : {false, true}) {
            for (char piece : std::string("qrbn")) {
                p.set_fen(before);
                std::string uci = white ? (capture ? "a7b8" : "a7a8") : (capture ? "a2b1" : "a2a1");
                uci += piece;
                const Move move(p, uci);
                State state{};
                Ply clock = 0;
                p.set_state(state, clock);
                if (!p.make_move(move, state, clock)) {
                    std::cerr << "Rejected legal promotion " << uci << '\n';
                    return 2;
                }
                const std::string promoted(1, white ? char(piece - 'a' + 'A') : piece);
                const auto rank = capture ? "1" + promoted : promoted + (white ? "r" : "R");
                check(uci, "make", white ? rank + "5k/8/8/8/8/8/8/7K b - - 0 1"
                                         : "7k/8/8/8/8/8/8/" + rank + "5K w - - 0 2");
                p.undo_move(move, state, clock);
                check(uci, "undo", before);
                ++cases;
            }
        }
    }
    std::cout << cases << " promotions, " << 2 * cases << " make/undo comparisons, "
              << failed << " mismatches\n";
    return failed != 0;
}
