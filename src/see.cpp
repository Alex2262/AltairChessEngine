

#include <vector>
#include <utility>
#include <iostream>
#include "see.h"

Bitboard get_all_attackers(const Position& position, Square square) {

    // Treat square like a pawn
    Bitboard pawn_attackers = (WHITE_PAWN_ATTACKS[square] & position.get_pieces(PAWN, BLACK)) |
            (BLACK_PAWN_ATTACKS[square] & position.get_pieces(PAWN, WHITE));

    // Treat square like a knight
    Bitboard knight_attackers = KNIGHT_ATTACKS[square] &
            (position.get_pieces(WHITE_KNIGHT) | position.get_pieces(BLACK_KNIGHT));

    // Treat square like a bishop
    Bitboard bishop_attacks = get_bishop_attacks(square, position.all_pieces);
    Bitboard bishop_attackers = bishop_attacks &
            (position.get_pieces(WHITE_BISHOP) | position.get_pieces(BLACK_BISHOP));

    // Treat square like a rook
    Bitboard rook_attacks = get_rook_attacks(square, position.all_pieces);
    Bitboard rook_attackers = rook_attacks &
            (position.get_pieces(WHITE_ROOK) | position.get_pieces(BLACK_ROOK));

    Bitboard queen_attackers = (bishop_attacks | rook_attacks) &
            (position.get_pieces(WHITE_QUEEN) | position.get_pieces(BLACK_QUEEN));

    Bitboard king_attackers = KING_ATTACKS[square] &
            (position.get_pieces(WHITE_KING) | position.get_pieces(BLACK_KING));

    return pawn_attackers | knight_attackers | bishop_attackers | rook_attackers | queen_attackers | king_attackers;
}


Score get_static_exchange_evaluation(Position& position, Move move, Score threshold) {
    assert(move != NO_MOVE);

    MoveType move_type = move.type();
    if (move_type == MOVE_TYPE_CASTLE) return true;
    if (move_type == MOVE_TYPE_PROMOTION) return true;
    if (move_type == MOVE_TYPE_EP) return true;

    Square origin_square = move.origin();
    Square target_square = move.target();

    Piece selected = position.board[origin_square];
    Piece occupied = position.board[target_square];

    Score exchange_value = SEE_values[occupied] - threshold;
    if (exchange_value < 0) return false; // If taking the opponent's piece without any risk is still negative

    exchange_value -= SEE_values[selected];
    if (exchange_value >= 0) return true; // If we risk our piece being fully lost and the exchange value is still >= 0

    Bitboard occupancy = position.all_pieces ^ from_square(origin_square);
    Bitboard attackers = get_all_attackers(position, target_square);

    Bitboard diagonal_attackers = position.get_pieces(WHITE_BISHOP) | position.get_pieces(BLACK_BISHOP) |
                                  position.get_pieces(WHITE_QUEEN) | position.get_pieces(BLACK_QUEEN);

    Bitboard horizontal_attackers = position.get_pieces(WHITE_ROOK) | position.get_pieces(BLACK_ROOK) |
                                    position.get_pieces(WHITE_QUEEN) | position.get_pieces(BLACK_QUEEN);

    // The exchange only removes attackers. Filter the root color masks
    // through occupancy and keep the simulated side local.
    Color next = ~position.side;
    const auto pieces_for = [&](Color color) {
        return color == position.side ? position.our_pieces : position.opp_pieces;
    };

    while (true) {

        // Removed used pieces from attackers
        attackers &= occupancy;

        Bitboard our_attackers = attackers & pieces_for(next);
        if (!our_attackers) break; // No attacking piece was found

        PieceType cheapest_attacker = KING;
        for (int piece = PAWN; piece < static_cast<int>(KING); piece++) {
            if (our_attackers & position.get_pieces(static_cast<PieceType>(piece), next)) {
                cheapest_attacker = static_cast<PieceType>(piece);
                break;
            }
        }

        next = ~next;

        exchange_value = -exchange_value - 1 - SEE_values[cheapest_attacker];
        if (exchange_value >= 0) {
            if (cheapest_attacker == KING && (attackers & pieces_for(next))) next = ~next;
            break;
        }

        occupancy ^= from_square(lsb(our_attackers & position.get_pieces(cheapest_attacker, ~next)));

        if (cheapest_attacker == PAWN || cheapest_attacker == BISHOP || cheapest_attacker == QUEEN) {
            attackers |= get_bishop_attacks(target_square, occupancy) & diagonal_attackers;
        }
        if (cheapest_attacker == ROOK || cheapest_attacker == QUEEN) {
            attackers |= get_rook_attacks(target_square, occupancy) & horizontal_attackers;
        }
    }


    return next != position.side;


}

