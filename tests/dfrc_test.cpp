// Standalone DFRC regression tests. Link with position, move, bitboard, useful and nnue.
#include "position.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void require(bool ok, const char* test) {
    if (!ok) throw std::runtime_error(test);
}

void compare(const Position& actual, const Position& expected) {
    require(actual.side == expected.side && actual.ep_square == expected.ep_square &&
            actual.castle_ability_bits == expected.castle_ability_bits, "side, ep or rights");
    require(std::equal(std::begin(actual.board), std::end(actual.board), expected.board) &&
            std::equal(std::begin(actual.pieces), std::end(actual.pieces), expected.pieces), "board or bitboards");
    require(actual.our_pieces == expected.our_pieces && actual.opp_pieces == expected.opp_pieces &&
            actual.all_pieces == expected.all_pieces && actual.empty_squares == expected.empty_squares &&
            actual.threats == expected.threats, "occupancy or threats");
    require(actual.hash_key == expected.hash_key && actual.np_hash_key == expected.np_hash_key &&
            actual.pawn_hash_key == expected.pawn_hash_key && actual.major_hash_key == expected.major_hash_key &&
            actual.minor_hash_key == expected.minor_hash_key, "incremental hashes");
    const auto& a = *actual.nnue_state.current_accumulator;
    const auto& b = *expected.nnue_state.current_accumulator;
    require(a.king_buckets == b.king_buckets && a.white == b.white && a.black == b.black,
            "incremental NNUE differs from full reset");
}

// Invert the Scharnagl numbering directly from the pieces on the board.
int index_of(const Position& p, Color color) {
    const int start = 56 * color;
    int odd = -1, even = -1, queen = -1, knight1 = -1, knight2 = -1;
    std::string rest;
    int non_bishops = 0, knight_slots = 0;
    for (int i = 0; i < 8; ++i) {
        const Piece piece = p.board[start + i];
        require(piece != EMPTY && get_color(piece) == color, "missing or wrong-colored piece");
        switch (get_piece_type(piece)) {
            case BISHOP:
                (i % 2 ? odd : even) = i / 2;
                continue;
            case QUEEN:
                queen = non_bishops++;
                continue;
            case KNIGHT:
                (knight1 < 0 ? knight1 : knight2) = knight_slots;
                break;
            case KING: rest += 'K'; break;
            case ROOK: rest += 'R'; break;
            default: throw std::runtime_error("unexpected back-rank piece");
        }
        ++non_bishops;
        ++knight_slots;
    }
    require(odd >= 0 && even >= 0 && queen >= 0 && rest == "RKR", "bishop colors or king/rook order");
    int pair = 0;
    for (int a = 0; a < 5; ++a) {
        for (int b = a + 1; b < 5; ++b, ++pair) {
            if (a == knight1 && b == knight2) return odd + 4*even + 16*queen + 96*pair;
        }
    }
    throw std::runtime_error("invalid knight pair");
}

void starts() {
    Position p, reference;
    reference.fischer_random_chess = true;
    // Begin with a non-start position to catch stale side, pawns, ep, rights and occupancy.
    p.set_fen("4k3/8/8/8/4P3/8/8/4K3 b - e3 0 1");
    for (int i = 0; i < 960; ++i) {
        const int j = 959 - i;
        p.set_dfrc(i + 960 * j);
        require(p.fischer_random_chess && p.side == WHITE && p.ep_square == NO_SQUARE &&
                p.castle_ability_bits == 15, "DFRC start fields");
        require(index_of(p, WHITE) == i && index_of(p, BLACK) == j, "Scharnagl indices");
        require(p.get_pieces(WHITE_PAWN) == 0xff00ULL &&
                p.get_pieces(BLACK_PAWN) == 0xff000000000000ULL, "initial pawns");
        reference.set_fen(p.get_fen(0));
        compare(p, reference);
        for (Color c : {WHITE, BLACK}) {
            for (int wing : {0, 1}) {
                require(p.starting_rook_pos[c][wing] == reference.starting_rook_pos[c][wing],
                        "wrong castling rook file");
            }
        }
    }
    p.set_dfrc(518 + 960 * 518);
    reference.set_fen(START_FEN.data());
    compare(p, reference);
}

std::string castle_fen(Color color, int king, int rook, int enemy, bool before) {
    std::string rank;
    int empty = 0;
    for (int i = 0; i < 8; ++i) {
        if (i == king || i == rook) {
            if (empty) rank += std::to_string(empty);
            empty = 0;
            rank += PIECE_MATCHER[get_piece(i == king ? KING : ROOK, color)];
        } else ++empty;
    }
    if (empty) rank += std::to_string(empty);
    std::string other = enemy == 0 ? "k7" : "7k";
    if (color == BLACK) other[enemy == 0 ? 0 : 1] = 'K';
    const std::string placement = (color == WHITE ? other : rank) + "/8/8/8/8/8/8/" + (color == WHITE ? rank : other);
    std::string rights = "-";
    if (before) rights[0] = static_cast<char>((color == WHITE ? 'A' : 'a') + rook);
    return placement + ((color == WHITE) == before ? " w " : " b ") + rights + " - 0 1";
}

// Exhaust all possible original king/rook file pairs, including stationary pieces and swaps.
void castles() {
    Position p, reference;
    p.fischer_random_chess = reference.fischer_random_chess = true;
    for (Color color : {WHITE, BLACK}) {
        for (int king = 1; king <= 6; ++king) {
            for (int rook = 0; rook < 8; ++rook) {
                if (rook == king) continue;
                const int enemy = rook == 0 ? 7 : 0;
                const int kt = king < rook ? 6 : 2, rt = king < rook ? 5 : 3;
                const auto before = castle_fen(color, king, rook, enemy, true);
                p.set_fen(before);
                Move castle(static_cast<Square>(56*color + king), static_cast<Square>(56*color + kt), MOVE_TYPE_CASTLE);
                auto uci = castle.get_uci(p);
                require(Move(p, uci) == castle && !castle.is_capture(p) && p.is_pseudo_legal(castle),
                        "castling representation");
                FixedVector<ScoredMove, MAX_MOVES> moves;
                p.get_pseudo_legal_moves<Movegen::All,true>(moves);
                require(std::count_if(moves.begin(), moves.end(), [castle](const auto& m){return m.move == castle;}) == 1,
                        "castling generation");
                Ply fifty = 0;
                State state;
                p.set_state(state, fifty);
                require(p.make_move(castle, state, fifty), "legal castle rejected");
                p.update_nnue(state);
                reference.set_fen(castle_fen(color, kt, rt, enemy, false));
                require(fifty == 1 && !p.castle_ability_bits, "castling clock or rights");
                compare(p, reference);
                p.undo_move(castle, state, fifty);
                reference.set_fen(before);
                require(fifty == 0, "clock after undo");
                compare(p, reference);
            }
        }
    }
}

// Moving the g-rook must keep the b-rook's right. A rook capture can clear two rights at once.
void rook_rights() {
    Position p, reference;
    p.fischer_random_chess = reference.fischer_random_chess = true;
    // Other rooks may have moved off the home rank since the opening.
    p.set_fen("1rk5/7r/8/8/8/8/R7/5KR1 w Kq - 0 1");
    require(p.starting_rook_pos[WHITE][0] == g1 && p.starting_rook_pos[BLACK][1] == b8,
            "X-FEN must select the home-rank rook");
    require(p.get_fen(0) == "1rk5/7r/8/8/8/8/R7/5KR1 w Kq - 0", "last rank in FEN");
    for (bool capture : {false, true}) {
        const std::string before = capture ? "4k1r1/8/8/8/8/8/8/1R2K1R1 b GBg - 0 1"
                                           : "4k1r1/8/8/8/8/8/8/1R2K1R1 w GBg - 0 1";
        p.set_fen(before);
        const Move move = capture ? Move(g8, g1) : Move(g1, g2);
        State state;
        Ply fifty = 0;
        p.set_state(state, fifty);
        require(p.make_move(move, state, fifty), "legal rook move rejected");
        p.update_nnue(state);
        reference.set_fen(capture ? "4k3/8/8/8/8/8/8/1R2K1r1 w B - 0 2"
                                  : "4k1r1/8/8/8/8/8/6R1/1R2K3 b Bg - 1 1");
        compare(p, reference);
        p.undo_move(move, state, fifty);
        reference.set_fen(before);
        compare(p, reference);
    }
}

} // namespace

int main() {
    starts();
    castles();
    rook_rights();
    std::cout << "DFRC passed: 960 indices per side, 84 castling file pairs, rook rights and undo.\n";
}
