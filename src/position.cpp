
#include <algorithm>
#include <stdexcept>
#include <iostream>
#include <bitset>
#include <regex>
#include "position.h"
#include "useful.h"
#include "attacks.h"
#include "zobrist.h"


std::ostream& operator << (std::ostream& os, const Position& position) {
    std::string new_board;

    auto pos = static_cast<Square>(56);
    for (int i = 0; i < 64; i++) {
        if (i != 0 && i % 8 == 0) {
            new_board += '\n';
            pos = static_cast<Square>(pos - 16);
        }

        Piece piece = position.board[pos];
        pos = static_cast<Square>(pos + 1);

        if (piece == EMPTY) {
            new_board += ". ";
            continue;
        }

        new_board += PIECE_MATCHER[piece];
        new_board += ' ';

    }

    os << new_board << std::endl << std::endl;
    os << "side: " << position.side << " ep: " << position.ep_square << " castle: " << position.castle_ability_bits
       << " hash: " << position.hash_key << std::endl << std::endl;

    return os;
}


void Position::clear_state_stack() {
    // Search indexes by ply from the root. set_state saves undo data and
    // make_move resets the NNUE changes before each move.
    for (int ply = 0; ply < TOTAL_MAX_DEPTH; ++ply) {
        State& state = state_stack[ply];
        state.in_check = -1;
        state.double_extensions = 0;
        state.move = NO_INFORMATIVE_MOVE;
        state.static_eval = NO_EVALUATION;
        state.excluded_move = NO_MOVE;
        state.NNUE_pushed = false;
    }
}

void Position::set_state(State& state, Ply fifty_move) const {
    state.current_ep_square = ep_square;
    state.current_castle_ability_bits = castle_ability_bits;
    state.current_hash_key = hash_key;
    state.current_pawn_hash_key = pawn_hash_key;
    state.current_np_hash_key = np_hash_key;
    state.current_major_hash_key = major_hash_key;
    state.current_minor_hash_key = minor_hash_key;
    state.current_fifty_move = fifty_move;
    state.threats = threats;
    state.saved_ours = our_pieces;
    state.saved_theirs = opp_pieces;
}

uint32_t Position::get_non_pawn_material_count() const {
    return popcount(all_pieces ^
        (get_pieces(PAWN, WHITE) | get_pieces(PAWN, BLACK) | get_pieces(KING, WHITE) | get_pieces(KING, BLACK)));
}

void Position::compute_hash_key() {
    hash_key = 0;
    pawn_hash_key = 0;
    np_hash_key = 0;
    major_hash_key = 0;
    minor_hash_key = 0;

    for (int piece = 0; piece < static_cast<int>(EMPTY); piece++) {
        Bitboard piece_bitboard = get_pieces(static_cast<Piece>(piece));
        while (piece_bitboard) {
            Square square = poplsb(piece_bitboard);
            hash_key ^= ZobristHashKeys.piece_hash_keys[piece][square];

            if (get_piece_type(static_cast<Piece>(piece)) == PAWN) {
                pawn_hash_key ^= ZobristHashKeys.piece_hash_keys[piece][square];
            }

            else {
                if (is_major(static_cast<Piece>(piece))) {
                    major_hash_key ^= ZobristHashKeys.piece_hash_keys[piece][square];
                }

                else if (is_minor(static_cast<Piece>(piece))) {
                    minor_hash_key ^= ZobristHashKeys.piece_hash_keys[piece][square];
                }

                np_hash_key ^= ZobristHashKeys.piece_hash_keys[piece][square];
            }
        }
    }

    if (ep_square != NO_SQUARE) hash_key ^= ZobristHashKeys.ep_hash_keys[ep_square];

    hash_key       ^= ZobristHashKeys.castle_hash_keys[castle_ability_bits];
    np_hash_key    ^= ZobristHashKeys.castle_hash_keys[castle_ability_bits];
    major_hash_key ^= ZobristHashKeys.castle_hash_keys[castle_ability_bits];

    if (side) {
        hash_key ^= ZobristHashKeys.side_hash_key;
    }
}


// Repetition depends on legal moves. A double push only distinguishes the
// position if at least one en passant capture is legal, even with a pinned pawn.
// Leave the transposition key and the caller's search stack untouched.
Hash Position::repetition_key() {
    if (ep_square == NO_SQUARE) return hash_key;

    const auto without_ep = hash_key ^ ZobristHashKeys.ep_hash_keys[ep_square];
    if (rank_of(ep_square) != (side == WHITE ? RANK_6 : RANK_3) || board[ep_square] != EMPTY ||
        board[ep_square + (side == WHITE ? SOUTH : NORTH)] != get_piece(PAWN, ~side))
        return without_ep;

    Bitboard candidates = get_pieces(PAWN, side) & get_pawn_attacks(ep_square, ~side);
    while (candidates) {
        const Move ep(poplsb(candidates), ep_square, MOVE_TYPE_EP);
        State saved{};
        Ply clock = 0;
        set_state(saved, clock);
        const bool legal = make_move(ep, saved, clock);
        undo_move(ep, saved, clock);
        if (legal) return hash_key;
    }
    return without_ep;
}

void Position::compute_threats() {
    threats = 0;

    const Color opp = ~side;

    const Bitboard occupancy = all_pieces;
    const Bitboard queens    = get_pieces(QUEEN, opp);

    Bitboard pawns      = get_pieces(PAWN, opp);
    Bitboard knights    = get_pieces(KNIGHT, opp);
    Bitboard diagonal   = queens | get_pieces(BISHOP, opp);
    Bitboard horizontal = queens | get_pieces(ROOK, opp);

    Bitboard pawn_forward_squares = opp == WHITE ? shift<NORTH>(pawns) : shift<SOUTH>(pawns);
    threats |= shift<WEST>(pawn_forward_squares) | shift<EAST>(pawn_forward_squares);

    while (knights) {
        const Square square = poplsb(knights);
        threats |= get_regular_piece_type_attacks<KNIGHT>(square, occupancy);
    }

    while (diagonal) {
        const Square square = poplsb(diagonal);
        threats |= get_regular_piece_type_attacks<BISHOP>(square, occupancy);
    }

    while (horizontal) {
        const Square square = poplsb(horizontal);
        threats |= get_regular_piece_type_attacks<ROOK>(square, occupancy);
    }

    threats |= get_regular_piece_type_attacks<KING>(get_king_pos(opp), occupancy);
}


FenInfo Position::set_fen(const std::string& fen_string) {

    const std::string reduced_fen_string = std::regex_replace(fen_string, std::regex("^ +| +$|( ) +"), "$1");
    std::vector<std::string> fen_tokens = split(reduced_fen_string, ' ');

    if (fen_tokens.size() < 4) {
        throw std::invalid_argument("Fen is incorrect");
    }

    const std::string position = fen_tokens[0];
    const std::string player = fen_tokens[1];
    const std::string castling = fen_tokens[2];
    const std::string en_passant = fen_tokens[3];

    const std::string half_move_clock = fen_tokens.size() >= 5 ? fen_tokens[4] : "0";
    const std::string full_move_counter = fen_tokens.size() >= 6 ? fen_tokens[5] : "1";

    side = (player == "w") ? WHITE : BLACK;

    for (int piece = WHITE_PAWN; piece < static_cast<int>(EMPTY); piece++) {
        pieces[piece] = 0ULL;
    }

    for (auto & square : board) {
        square = EMPTY;
    }

    auto pos = static_cast<Square>(56);

    // Parsing the main 8x8 board part while adding appropriate padding
    for (char c : position) {
        if (c == '/' ) {
            pos = static_cast<Square>(pos - 16);
        } else if (std::isdigit(c)) {
            for (int empty_amt = 0; empty_amt < c - '0'; empty_amt++) {
                board[pos] = EMPTY;
                pos = static_cast<Square>(pos + 1);
            }
        } else if (std::isalpha(c)) {
            Piece piece = piece_to_num(c);
            place_piece(piece, pos);
            pos = static_cast<Square>(pos + 1);
        }
    }

    castle_ability_bits = 0;
    starting_rook_pos[WHITE][0] = h1;
    starting_rook_pos[WHITE][1] = a1;
    starting_rook_pos[BLACK][0] = h8;
    starting_rook_pos[BLACK][1] = a8;

    for (char c : castling) {
        if (c == '-') continue;
        if (fischer_random_chess) {

            const Color castle_flag_color = isupper(c) ? WHITE : BLACK;
            const char castle_flag = static_cast<char>(tolower(static_cast<char>(c)));

            if (castle_flag == 'k' || castle_flag == 'q') {
                // X-FEN names the outermost rook on the home rank.
                const auto home = get_pieces(ROOK, castle_flag_color) & (0xffULL << (56 * castle_flag_color));
                if (!home) continue;
                const bool left = castle_flag == 'q';
                const Square rook = left ? lsb(home) : msb(home);
                const Square king = get_king_pos(castle_flag_color);
                if (rank_of(king) != rank_of(rook) || (left ? rook >= king : rook <= king)) continue;
                starting_rook_pos[castle_flag_color][left] = rook;
                castle_ability_bits |= (left ? 2 : 1) << (2 * castle_flag_color);
            }

            else {
                const int rook_file = castle_flag - 'a';
                const int king_file = static_cast<int>(file_of(get_king_pos(castle_flag_color)));

                if (rook_file > king_file) {
                    starting_rook_pos[castle_flag_color][0] = static_cast<Square>(rook_file + 56 * castle_flag_color);
                    castle_ability_bits |= (castle_flag_color == WHITE) ? 1 : 4;
                } else {
                    starting_rook_pos[castle_flag_color][1] = static_cast<Square>(rook_file + 56 * castle_flag_color);
                    castle_ability_bits |= (castle_flag_color == WHITE) ? 2 : 8;
                }
            }
        }

        else {
            if (c == 'K') castle_ability_bits |= 1;
            else if (c == 'Q') castle_ability_bits |= 2;
            else if (c == 'k') castle_ability_bits |= 4;
            else if (c == 'q') castle_ability_bits |= 8;
        }
    }

    if (en_passant.size() > 1) {
        auto square = static_cast<Square>((en_passant[1] - '1') * 8 + en_passant[0] - 'a');
        ep_square = square;
    } else {
        ep_square = NO_SQUARE;
    }

    our_pieces = get_our_pieces();
    opp_pieces = get_opp_pieces();
    all_pieces = get_all_pieces();
    empty_squares = get_empty_squares();

    compute_hash_key();
    compute_threats();

    nnue_state.reset_nnue(*this);

    return {static_cast<Ply>(std::stoi(half_move_clock)), static_cast<Ply>(std::stoi(full_move_counter))};
}

std::string Position::get_fen(Ply fifty_move) const {
    std::string fen;

    int empty = 0;
    for (int i = 0; i < 64; i++) {
        int square = i ^ 56;
        if (i != 0 && i % 8 == 0) {
            if (empty) fen += std::to_string(empty);
            empty = 0;
            fen += "/";
        }

        Piece piece = board[square];
        if (piece == EMPTY) empty++;
        else {
            if (empty) fen += std::to_string(empty);
            empty = 0;

            fen += PIECE_MATCHER[piece];
        }
    }

    if (empty) fen += std::to_string(empty);
    fen += " ";
    fen += side == WHITE ? "w" : "b";

    fen += " ";

    if (castle_ability_bits == 0) fen += "-";
    if ((castle_ability_bits & 1) == 1) fen += "K";
    if ((castle_ability_bits & 2) == 2) fen += "Q";
    if ((castle_ability_bits & 4) == 4) fen += "k";
    if ((castle_ability_bits & 8) == 8) fen += "q";

    fen += " ";
    if (ep_square == NO_SQUARE) fen += "-";
    else {
        fen += char(ep_square % 8 + 'a');
        fen += char(ep_square / 8 + '1');
    }

    fen += " ";
    fen += std::to_string(fifty_move);

    return fen;
}

void Position::set_frc_side(Color color, int index) {

    // Based on the Scharnagl Numbering Scheme:
    // https://en.wikipedia.org/wiki/Fischer_random_chess_numbering_scheme

    if (index < 0 || index >= 960) throw std::out_of_range("Invalid FRC index");

    // Bishops
    const Square bishop_1 = static_cast<Square>(bishop_ordering_1[color][index % 4]);
    index /= 4;

    const Square bishop_2 = static_cast<Square>(bishop_ordering_2[color][index % 4]);
    index /= 4;

    place_piece(get_piece(BISHOP, color), bishop_1);
    place_piece(get_piece(BISHOP, color), bishop_2);

    std::vector<Square> empty_back_rank;
    empty_back_rank.reserve(6);
    for (int file = 0; file < 8; ++file) {
        const auto square = static_cast<Square>(56 * color + file);
        if (square != bishop_1 && square != bishop_2) empty_back_rank.push_back(square);
    }

    // Queen
    place_piece(get_piece(QUEEN, color), empty_back_rank[index % 6]);
    empty_back_rank.erase(empty_back_rank.begin() + (index % 6));

    index /= 6;

    // Scharnagl enumerates the ten unordered knight pairs in the five open files.
    // Remove the higher index first so both indices refer to the same list.
    static constexpr int knight_pairs[10][2] = {
        {0, 1}, {0, 2}, {0, 3}, {0, 4}, {1, 2},
        {1, 3}, {1, 4}, {2, 3}, {2, 4}, {3, 4}
    };
    for (int slot : {knight_pairs[index][1], knight_pairs[index][0]}) {
        place_piece(get_piece(KNIGHT, color), empty_back_rank[slot]);
        empty_back_rank.erase(empty_back_rank.begin() + slot);
    }

    place_piece(get_piece(ROOK, color), empty_back_rank[0]);
    place_piece(get_piece(KING, color), empty_back_rank[1]);
    place_piece(get_piece(ROOK, color), empty_back_rank[2]);
    starting_rook_pos[color][0] = empty_back_rank[2];
    starting_rook_pos[color][1] = empty_back_rank[0];
}

void Position::set_dfrc(int index) {
    if (index < 0 || index >= 960 * 960) throw std::out_of_range("Invalid DFRC index");

    fischer_random_chess = true;
    side = WHITE;
    castle_ability_bits = 0xf;
    ep_square = NO_SQUARE;
    std::fill(std::begin(pieces), std::end(pieces), 0ULL);
    std::fill(std::begin(board), std::end(board), EMPTY);
    for (int file = 0; file < 8; ++file) {
        place_piece(WHITE_PAWN, static_cast<Square>(a2 + file));
        place_piece(BLACK_PAWN, static_cast<Square>(a7 + file));
    }

    set_frc_side(WHITE, index % 960);
    set_frc_side(BLACK, index / 960);

    our_pieces = get_our_pieces();
    opp_pieces = get_opp_pieces();
    all_pieces = get_all_pieces();
    empty_squares = get_empty_squares();
    compute_hash_key();
    compute_threats();
    nnue_state.reset_nnue(*this);
}


bool Position::is_pseudo_legal(Move move) const {

    if (move == NO_MOVE) return false;

    const Square origin_square = move.origin();
    const Square target_square = move.target();
    const Piece selected = board[origin_square];
    const Piece occupied = board[target_square];
    const MoveType move_type = move.type();

    if (selected == EMPTY || get_color(selected) != side) return false;
    const PieceType selected_type = get_piece_type(selected);

    bool capture = false;

    if (occupied != EMPTY) {
        if (get_color(occupied) == side) {
            if (!(fischer_random_chess && move_type == MOVE_TYPE_CASTLE && selected_type == KING
                  && (occupied == get_piece(ROOK, side) || occupied == selected))) return false;
        } else capture = true;
    }

    if (move_type == MOVE_TYPE_CASTLE) {
        if (selected_type != KING) return false;
        if (rank_of(origin_square) != side * RANK_8) return false;

        const int color_shift = 56 * side;
        const Square appropriate_target_square_q = static_cast<Square>(c1 ^ color_shift);
        const Square appropriate_target_square_k = static_cast<Square>(g1 ^ color_shift);

        const Square rook_target_square_q = appropriate_target_square_q + EAST;
        const Square rook_target_square_k = appropriate_target_square_k + WEST;

        if (target_square == appropriate_target_square_q) {
            if ((side == WHITE && (castle_ability_bits & 2) != 2) ||
                (side == BLACK && (castle_ability_bits & 8) != 8)) return false;

            if (board[starting_rook_pos[side][1]] != get_piece(ROOK, side)) return false;

            for (int temp_pos = static_cast<int>(origin_square) - 1; temp_pos > static_cast<int>(starting_rook_pos[side][1]); temp_pos--) {
                if (board[temp_pos] != EMPTY) return false;
            }

            if (fischer_random_chess) {
                if (origin_square < rook_target_square_q) {
                    if (board[appropriate_target_square_q] != EMPTY && board[appropriate_target_square_q] != get_piece(KING, side)) return false;
                    if (board[rook_target_square_q] != EMPTY) return false;
                } else if (origin_square > rook_target_square_q) {
                    for (int temp_square = target_square; temp_square < static_cast<int>(starting_rook_pos[side][1]); temp_square++) {
                        if (board[temp_square] != EMPTY) return false;
                    }
                }
            }

            return true;
        }

        else if (target_square == appropriate_target_square_k) {
            if ((side == WHITE && (castle_ability_bits & 1) != 1) ||
                (side == BLACK && (castle_ability_bits & 4) != 4)) return false;

            if (board[starting_rook_pos[side][0]] != get_piece(ROOK, side)) return false;

            for (int temp_pos = static_cast<int>(origin_square) + 1; temp_pos < static_cast<int>(starting_rook_pos[side][0]); temp_pos++) {
                if (board[temp_pos] != EMPTY) return false;
            }

            if (fischer_random_chess) {
                if (origin_square > rook_target_square_k) {
                    if (board[rook_target_square_k] != EMPTY) return false;
                } else if (origin_square < rook_target_square_k) {
                    for (int temp_square = target_square; temp_square > static_cast<int>(starting_rook_pos[side][0]); temp_square--) {
                        if (board[temp_square] != EMPTY) return false;
                    }
                }
            }

            return true;
        }

        return false;
    }

    else if (move_type == MOVE_TYPE_EP) {
        return target_square == ep_square &&
            (get_pawn_attacks(target_square, ~side) & get_pieces(PAWN, side) & from_square(origin_square));
    }

    if (selected_type == PAWN) {
        if ((side == WHITE && target_square <= origin_square) ||
            (side == BLACK && target_square >= origin_square)) return false;

        const Rank end_rank = ~side * RANK_8;
        const Rank target_rank = rank_of(target_square);
        const Rank origin_rank = rank_of(origin_square);

        if (move_type == MOVE_TYPE_PROMOTION && target_rank != end_rank) return false;
        if (move_type != MOVE_TYPE_PROMOTION && target_rank == end_rank) return false;

        if (file_of(target_square) == file_of(origin_square)) {
            if (capture) return false;
        } else {
            if (!capture) return false;
            if (!(get_pawn_attacks(origin_square, side) & from_square(target_square))) return false;
        }

        int rank_diff = abs(static_cast<int>(target_rank) - static_cast<int>(origin_rank));
        if (rank_diff > 2) return false;
        else if (rank_diff == 2) {
            if (side == WHITE &&
                (origin_rank != RANK_2 || board[origin_square + NORTH] != EMPTY)) return false;
            if (side == BLACK &&
                (origin_rank != RANK_7 || board[origin_square + SOUTH] != EMPTY)) return false;
        }
    }

    else {
        if (move_type != MOVE_TYPE_NORMAL) return false;
        Bitboard attacks = get_regular_piece_type_attacks_nt(selected_type, origin_square, all_pieces);
        if (!(attacks & from_square(target_square))) return false;
    }

    return true;
}


void Position::make_null_move(State& state, Ply& fifty_move) {
    side = ~side;
    hash_key ^= ZobristHashKeys.side_hash_key;

    state.move = NO_INFORMATIVE_MOVE;
    state.NNUE_pushed = false;

    if (ep_square != NO_SQUARE) {
        hash_key ^= ZobristHashKeys.ep_hash_keys[ep_square];
        ep_square = NO_SQUARE;
    }

    fifty_move = 0;

    std::swap(our_pieces, opp_pieces);

    compute_threats();
}

void Position::undo_null_move(State& state, Ply& fifty_move) {
    side       = ~side;
    ep_square  = state.current_ep_square;
    threats    = state.threats;
    fifty_move = state.current_fifty_move;

    hash_key       = state.current_hash_key;
    pawn_hash_key  = state.current_pawn_hash_key;
    np_hash_key    = state.current_np_hash_key;
    major_hash_key = state.current_major_hash_key;
    minor_hash_key = state.current_minor_hash_key;

    std::swap(our_pieces, opp_pieces);
}


bool Position::make_move(Move move, State& state, Ply& fifty_move) {

    Square castled_pos_origin = NO_SQUARE;
    Square castled_pos_target = NO_SQUARE;

    // Get move info
    const Square    origin_square = move.origin();
    const Square    target_square = move.target();
    const Piece     selected      = board[origin_square];
    const Piece     occupied      = board[target_square];
    const MoveType  move_type     = move.type();
    const PieceType selected_type = get_piece_type(selected);
    const PieceType occupied_type = occupied == EMPTY ? NONE : get_piece_type(occupied);

    state.move = InformativeMove(move, selected, occupied);
    state.NNUE_pushed = false;
    state.activations.clear();
    state.deactivations.clear();
    state.king_bucket_update = {};

    bool legal = true;

    fifty_move++;

    const Hash selected_origin_hash = ZobristHashKeys.piece_hash_keys[selected][origin_square];
    const Hash selected_target_hash = ZobristHashKeys.piece_hash_keys[selected][target_square];

    // Handle captures
    if (move.is_capture(*this)) {
        const Hash occupied_target_hash = ZobristHashKeys.piece_hash_keys[occupied][target_square];
        remove_piece(occupied, target_square);
        state.deactivations.push_back({occupied, target_square});
        hash_key ^= occupied_target_hash;
        if (occupied_type == PAWN) pawn_hash_key ^= occupied_target_hash;
        else np_hash_key ^= occupied_target_hash;
        if (is_major(occupied)) major_hash_key ^= occupied_target_hash;
        else if (is_minor(occupied)) minor_hash_key ^= occupied_target_hash;

        fifty_move = 0;
    }

    // -- Make the actual pseudo-legal move --
    if (move_type == MOVE_TYPE_NORMAL) {
        const Hash delta = selected_origin_hash ^ selected_target_hash;
        place_piece(selected, target_square);
        remove_piece(selected, origin_square);
        state.activations.push_back({selected, target_square});
        state.deactivations.push_back({selected, origin_square});
        hash_key ^= delta;
        if (selected_type == PAWN) pawn_hash_key ^= delta;
        else np_hash_key ^= delta;
        if (is_major(selected)) major_hash_key ^= delta;
        else if (is_minor(selected)) minor_hash_key ^= delta;
    }

    else if (move_type == MOVE_TYPE_EP) {
        place_piece(selected, target_square);
        state.activations.push_back({selected, target_square});
        hash_key ^= selected_target_hash;
        pawn_hash_key ^= selected_target_hash;

        // Find and remove the captured EP pawn
        const auto captured_square = static_cast<Square>(target_square + static_cast<Square>(side == WHITE ? SOUTH : NORTH));
        const Piece captured_pawn  = board[captured_square];
        state.deactivations.push_back({captured_pawn, captured_square});

        const Hash captured_pawn_hash = ZobristHashKeys.piece_hash_keys[captured_pawn][captured_square];
        hash_key ^= captured_pawn_hash;
        pawn_hash_key ^= captured_pawn_hash;
        remove_piece(captured_pawn, captured_square);
    }

    else if (move_type == MOVE_TYPE_CASTLE) {
        legal = !is_attacked(get_king_pos(side), side);

        // Get rook locations
        if (target_square == c1 || target_square == c8) {   // Queen side
            castled_pos_origin = starting_rook_pos[side][1];                // Rook origin square
            castled_pos_target = static_cast<Square>(target_square + 1);    // Rook target square
        } else {                                            // King side
            castled_pos_origin = starting_rook_pos[side][0];                // Rook origin square
            castled_pos_target = static_cast<Square>(target_square - 1);    // Rook target square
        }

        // Move the Rook
        if (castled_pos_origin != castled_pos_target) {
            const Piece origin_rook = board[castled_pos_origin];
            state.deactivations.push_back({origin_rook, castled_pos_origin});
            state.activations.push_back({origin_rook, castled_pos_target});

            const Hash origin_rook_hash = ZobristHashKeys.piece_hash_keys[origin_rook][castled_pos_origin];
            const Hash target_rook_hash = ZobristHashKeys.piece_hash_keys[origin_rook][castled_pos_target];
            hash_key ^= origin_rook_hash;
            hash_key ^= target_rook_hash;
            np_hash_key ^= origin_rook_hash;
            np_hash_key ^= target_rook_hash;
            major_hash_key ^= origin_rook_hash;
            major_hash_key ^= target_rook_hash;
            remove_piece(origin_rook, castled_pos_origin);
            place_piece(get_piece(ROOK, side), castled_pos_target);
        }

        // Move the king now (after moving the rook due to FRC edge-cases where the king and rook swap places)
        if (origin_square != target_square) {
            place_piece(selected, target_square);
            state.activations.push_back({selected, target_square});
            hash_key ^= selected_target_hash;
            np_hash_key ^= selected_target_hash;
            major_hash_key ^= selected_target_hash;
        }
    }

    else if (move_type == MOVE_TYPE_PROMOTION) {
        auto promotion_piece = static_cast<Piece>(move.promotion_type() + 1 + side * COLOR_OFFSET);
        place_piece(promotion_piece, target_square);
        state.activations.push_back({promotion_piece, target_square});
        const Hash promotion_hash = ZobristHashKeys.piece_hash_keys[promotion_piece][target_square];
        hash_key ^= promotion_hash;
        np_hash_key ^= promotion_hash;
        if (is_major(promotion_piece)) major_hash_key ^= promotion_hash;
        else if (is_minor(promotion_piece)) minor_hash_key ^= promotion_hash;
    }

    // Remove the piece from the source square except for some FRC edge cases
    // (If the king goes to the same location then no need to change anything)
    if (move_type != MOVE_TYPE_NORMAL && target_square != origin_square) {
        remove_piece(selected, origin_square);

        state.deactivations.push_back({selected, origin_square});
        hash_key ^= selected_origin_hash;
        if (selected_type == PAWN) pawn_hash_key ^= selected_origin_hash;
        else np_hash_key ^= selected_origin_hash;
        if (is_major(selected)) major_hash_key ^= selected_origin_hash;
        else if (is_minor(selected)) minor_hash_key ^= selected_origin_hash;

        // The rook and king have swapped in FRC, and we just removed the piece on the rook's target square,
        // so we need to set the rook back onto this location
        if (castled_pos_target == origin_square) board[castled_pos_target] = get_piece(ROOK, side);
    }

    // -- Legal move checking --
    // Return False if we are in check after our move or castling isn't legal.
    if (!legal) return false;

    // Update information for getting attacked squares
    if (move_type == MOVE_TYPE_NORMAL) {
        our_pieces ^= from_square(origin_square) | from_square(target_square);
        opp_pieces &= ~from_square(target_square);
    } else {
        our_pieces = get_our_pieces();
        opp_pieces = get_opp_pieces();
    }
    all_pieces = get_all_pieces();
    empty_squares = get_empty_squares();

    // Continue legal move checking
    if (is_attacked(get_king_pos(side), side)) return false;
    if (castled_pos_origin != NO_SQUARE) {
        // We need to check all the squares in between the king's destination square and original square, excluding
        // the original square since we already checked that earlier.
        if (target_square == c1 || target_square == c8) {  // Queen side castling
            for (int temp_pos = static_cast<int>(origin_square) - 1; temp_pos > static_cast<int>(target_square); temp_pos--) {
                if (is_attacked(static_cast<Square>(temp_pos), side)) return false;
            }
        } else {                                           // King side castling
            for (int temp_pos = static_cast<int>(origin_square) + 1; temp_pos < static_cast<int>(target_square); temp_pos++) {
                if (is_attacked(static_cast<Square>(temp_pos), side)) return false;
            }
        }
    }

    // --- The move is legal ---
    if (selected == WHITE_PAWN || selected == BLACK_PAWN) fifty_move = 0;

    // -- En Passant Resetting --
    // Double Pawn Push
    if ((selected == WHITE_PAWN || selected == BLACK_PAWN) && abs(static_cast<int>(target_square - origin_square)) == NORTH_NORTH) {
        // Reset the previously hashed ep square if it exists
        if (ep_square != NO_SQUARE) hash_key ^= ZobristHashKeys.ep_hash_keys[ep_square];

        ep_square = static_cast<Square>(target_square + static_cast<Square>(side == WHITE ? SOUTH : NORTH));
        hash_key ^= ZobristHashKeys.ep_hash_keys[ep_square];  // Set new EP hash
    }

    // If it is not a double pawn push then we must reset it if there was a previous EP
    else if (ep_square != NO_SQUARE) {
        hash_key ^= ZobristHashKeys.ep_hash_keys[ep_square];
        ep_square = NO_SQUARE;
    }

    // -- Update Castling Rights --
    // Reset the castling rights first
    const Hash cab_hash_pre = ZobristHashKeys.castle_hash_keys[castle_ability_bits];
    hash_key       ^= cab_hash_pre;
    np_hash_key    ^= cab_hash_pre;
    major_hash_key ^= cab_hash_pre;

    // King moves
    if (selected == WHITE_KING) {
        castle_ability_bits &= ~(1 << 0);
        castle_ability_bits &= ~(1 << 1);

        const int king_bucket = KING_BUCKET_MAP[target_square];
        if (king_bucket != nnue_state.current_accumulator->king_buckets[side]) {
            state.king_bucket_update.update_necessary = true;
            state.king_bucket_update.side = WHITE;
            state.king_bucket_update.bucket = king_bucket;
        }

    } else if (selected == BLACK_KING) {
        castle_ability_bits &= ~(1 << 2);
        castle_ability_bits &= ~(1 << 3);

        const int king_bucket = KING_BUCKET_MAP[target_square ^ 56];
        if (king_bucket != nnue_state.current_accumulator->king_buckets[side]) {
            state.king_bucket_update.update_necessary = true;
            state.king_bucket_update.side = BLACK;
            state.king_bucket_update.bucket = king_bucket;
        }
    }

    // Rook moves or is captured
    if (origin_square == starting_rook_pos[WHITE][0] ||
        target_square == starting_rook_pos[WHITE][0]) castle_ability_bits &= ~(1 << 0);
    if (origin_square == starting_rook_pos[WHITE][1] ||
        target_square == starting_rook_pos[WHITE][1]) castle_ability_bits &= ~(1 << 1);
    if (origin_square == starting_rook_pos[BLACK][0] ||
        target_square == starting_rook_pos[BLACK][0]) castle_ability_bits &= ~(1 << 2);
    if (origin_square == starting_rook_pos[BLACK][1] ||
        target_square == starting_rook_pos[BLACK][1]) castle_ability_bits &= ~(1 << 3);

    // Hash it back
    const Hash cab_hash_post = ZobristHashKeys.castle_hash_keys[castle_ability_bits];
    hash_key       ^= cab_hash_post;
    np_hash_key    ^= cab_hash_post;
    major_hash_key ^= cab_hash_post;

    hash_key ^= ZobristHashKeys.side_hash_key;
    side = ~side;

    std::swap(our_pieces, opp_pieces);

    compute_threats();

    return true;
}


void Position::undo_move(Move move, State& state, Ply& fifty_move) {

    Square castled_pos_origin = NO_SQUARE;
    Square castled_pos_target = NO_SQUARE;

    // Get move info
    const Square   origin_square = move.origin();
    const Square   target_square = move.target();
    const Piece    selected      = state.move.selected();
    const Piece    occupied      = state.move.occupied();
    const MoveType move_type     = move.type();

    if (state.NNUE_pushed) nnue_state.pop();

    // Reset certain information
    side = get_color(selected);

    hash_key            = state.current_hash_key;
    pawn_hash_key       = state.current_pawn_hash_key;
    np_hash_key         = state.current_np_hash_key;
    major_hash_key      = state.current_major_hash_key;
    minor_hash_key      = state.current_minor_hash_key;
    threats             = state.threats;
    fifty_move          = state.current_fifty_move;
    ep_square           = state.current_ep_square;
    castle_ability_bits = state.current_castle_ability_bits;

    if (move_type == MOVE_TYPE_EP) {
        // Find and replace the captured EP pawn
        auto captured_square = static_cast<Square>(target_square + static_cast<Square>(side == WHITE ? SOUTH : NORTH));
        place_piece(side == WHITE ? BLACK_PAWN : WHITE_PAWN, captured_square);
    }

    else if (move_type == MOVE_TYPE_CASTLE) {
        // Get rook locations
        if (target_square == c1 || target_square == c8) {   // Queen side
            castled_pos_origin = starting_rook_pos[side][1];                // Rook origin square
            castled_pos_target = static_cast<Square>(target_square + 1);    // Rook target square
        } else {                                            // King side
            castled_pos_origin = starting_rook_pos[side][0];                // Rook origin square
            castled_pos_target = static_cast<Square>(target_square - 1);    // Rook target square
        }

        // Move the Rook back
        remove_piece(board[castled_pos_target], castled_pos_target);
        place_piece(get_piece(ROOK, side), castled_pos_origin);
    }

    // Set the occupied piece back except in FRC edge cases
    if (castled_pos_origin == target_square) {
        // The rook and king have swapped in FRC, and the rook has been placed in this square; however,
        // the king in the Bitboard hasn't been removed yet and must be removed.
        pieces[selected] &= ~(1ULL << target_square);
    } else {
        remove_piece(board[target_square], target_square);
        if (occupied < EMPTY) place_piece(occupied, target_square);
    }

    place_piece(selected, origin_square);

    our_pieces = state.saved_ours;
    opp_pieces = state.saved_theirs;
    all_pieces = get_all_pieces();
    empty_squares = get_empty_squares();
}


void Position::update_nnue(State& state, bool defer) {
    state.NNUE_pushed = true;
    // Legal normal moves, promotions and EP have exactly one added
    // and one or two removed features. Other shapes use the original path.
    const auto removed = state.deactivations.size();
    if (!state.king_bucket_update.update_necessary && state.activations.size() == 1
        && (removed == 1 || removed == 2)) {
        auto& a = nnue_state.accumulator_stack.emplace_back();
        a.king_buckets = (&a)[-1].king_buckets;
        nnue_state.current_accumulator = &a;
        const auto index = [&](const NNUpdate& u) {
            return nnue_state.get_feature_indices(u.piece, u.square);
        };
        a.delta[0] = index(state.activations[0]);
        a.delta[1] = index(state.deactivations[0]);
        if (removed == 2) a.delta[2] = index(state.deactivations[1]);
        a.pending = unsigned(removed);
        if (!defer) nnue_state.materialize();
        return;
    }
    nnue_state.materialize();
    nnue_state.push();

    const Color bucket_side = state.king_bucket_update.side;

    if (state.king_bucket_update.update_necessary) {
        nnue_state.current_accumulator->king_buckets[bucket_side] = state.king_bucket_update.bucket;
        nnue_state.reset_side(*this, bucket_side);

        const Color opp_bucket_side = ~bucket_side;

        for (NNUpdate& nn_update : state.activations) {
            nnue_state.update_feature_side<ACTIVATE>(nn_update.piece, nn_update.square, opp_bucket_side);
        }

        for (NNUpdate& nn_update : state.deactivations) {
            nnue_state.update_feature_side<DEACTIVATE>(nn_update.piece, nn_update.square, opp_bucket_side);
        }
    }

    else {
        for (NNUpdate& nn_update : state.activations) {
            nnue_state.update_feature<ACTIVATE>(nn_update.piece, nn_update.square);
        }

        for (NNUpdate& nn_update : state.deactivations) {
            nnue_state.update_feature<DEACTIVATE>(nn_update.piece, nn_update.square);
        }
    }
}
