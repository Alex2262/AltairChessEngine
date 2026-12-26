// Scripted moves only. The self-play loop and output writer are never started.
#include "datagen.h"
#include <algorithm>
#include <array>
#include <bit>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void require(bool ok, const char* test) {
    if (!ok) throw std::runtime_error(test);
}

void play(Datagen_Thread& worker, std::string uci) {
    auto& state = worker.engine->thread_states[0];
    const auto before = state.game_ply;
    worker.play_move(Move(state.position, uci));
    require(state.game_ply == before + 1 &&
            state.repetition_table[state.game_ply] == state.position.repetition_key(),
            "missing or duplicate history entry");
}

void played_history(Datagen_Thread& worker) {
    auto& state = worker.engine->thread_states[0];
    auto& pos = state.position;
    worker.begin_game();
    const Hash initial = pos.hash_key;
    require(state.game_ply == 0 && state.repetition_table[0] == initial, "initial position");
    for (auto move : {"g1f3", "g8f6", "f3g1", "f6g8"}) play(worker, move);
    require(state.detect_repetition() && !state.detect_repetition(3), "second occurrence");

    std::array<Hash, 5> prefix;
    std::copy_n(state.repetition_table, prefix.size(), prefix.begin());
    const auto accumulator = pos.nnue_state.current_accumulator;
    search(*worker.engine);
    require(state.node_count > 0 && state.game_ply == 4 && state.fifty_move == 4 &&
            state.search_ply == 0 && pos.hash_key == initial &&
            pos.nnue_state.current_accumulator == accumulator &&
            std::equal(prefix.begin(), prefix.end(), state.repetition_table), "search changed played history");
    for (auto move : {"g1f3", "g8f6", "f3g1"}) {
        play(worker, move);
        require(!state.detect_repetition(3), "premature draw");
    }
    play(worker, "f6g8");
    require(state.detect_repetition(3), "third occurrence including the start");

    worker.begin_game(17 + 960 * 723);
    require(state.game_ply == 0 && state.fifty_move == 0 && !state.detect_repetition() &&
            pos.fischer_random_chess && state.repetition_table[0] == pos.hash_key &&
            pos.hash_key != initial && state.repetition_table[4] == 0, "DFRC history reset");
    worker.begin_game();
    require(!pos.fischer_random_chess && pos.hash_key == initial &&
            state.repetition_table[0] == initial, "orthodox history reset");

    play(worker, "e2e4");
    require(pos.ep_square == e3 && state.repetition_table[1] != pos.hash_key, "uncapturable ep");
    for (int cycle = 1; cycle <= 2; ++cycle) {
        for (auto move : {"g8f6", "g1f3", "f6g8", "f3g1"}) play(worker, move);
        require(state.fifty_move == cycle * 4 && state.detect_repetition() &&
                state.detect_repetition(3) == (cycle == 2), "first position after a pawn move");
    }

    worker.begin_game();
    pos.set_fen("4k1n1/8/8/8/8/8/8/4K2R w K - 0 1");
    state.repetition_table[0] = pos.repetition_key();
    for (int cycle = 1; cycle <= 2; ++cycle) {
        for (auto move : {"h1h2", "g8f6", "h2h1", "f6g8"}) play(worker, move);
        require(state.detect_repetition() == (cycle == 2) && !state.detect_repetition(3),
                "lost castling rights change the position");
    }

    worker.begin_game();
    for (auto move : {"e2e4", "a7a6", "e4e5", "d7d5"}) play(worker, move);
    const auto ep_key = pos.hash_key;
    require(state.repetition_table[4] == ep_key && pos.ep_square == d6, "legal ep after double push");
    search(*worker.engine);
    require(state.game_ply == 4 && state.repetition_table[4] == ep_key &&
            pos.ep_square == d6 && pos.hash_key == ep_key, "search changed ep history");
    play(worker, "e5d6");
    require(pos.board[d5] == EMPTY && pos.board[d6] == WHITE_PAWN &&
            state.fifty_move == 0 && !state.detect_repetition(), "played ep capture");

    worker.begin_game();
    pos.set_fen("4r1k1/8/8/3pP3/8/8/8/4K3 w - d6 0 1");
    state.repetition_table[0] = pos.repetition_key();
    const auto before = pos.hash_key;
    bool rejected = false;
    try {
        worker.play_move(Move(e5, d6, MOVE_TYPE_EP));
    } catch (const std::logic_error&) {
        rejected = true;
    }
    require(rejected && state.game_ply == 0 && pos.hash_key == before &&
            state.repetition_table[0] == pos.repetition_key(), "illegal move changed history");
}

void check_ep(const std::string& board, const std::string& target, bool legal) {
    Position pos;
    pos.set_fen(board + " - 0 1");
    const auto without_ep = pos.hash_key;
    pos.set_fen(board + " " + target + " 0 1");
    const auto with_ep = pos.hash_key;
    const auto fen = pos.get_fen(0);
    const auto threats = pos.threats;
    const auto accumulator = pos.nnue_state.current_accumulator;
    require(with_ep != without_ep && pos.repetition_key() == (legal ? with_ep : without_ep),
            "en passant legality");
    require(pos.hash_key == with_ep && pos.get_fen(0) == fen && pos.threats == threats &&
            pos.nnue_state.current_accumulator == accumulator, "ep probe changed the position");
}

} // namespace

int main() {
    Datagen_Thread worker(0, 42);
    worker.initialize_engine();
    auto& state = worker.engine->thread_states[0];
    Score correction = 1024;
    state.update_correction_history_entry(correction, 3, -512);
    require(correction == -1040, "ordinary correction-history interpolation");
    state.update_correction_history_entry(correction, 9, 97961);
    require(correction == correction_history_max, "positive mate correction overflow");
    state.update_correction_history_entry(correction, 9, -97961);
    require(correction == -correction_history_max, "negative mate correction overflow");
    state.position.state_stack[22].double_extensions = 8;
    state.position.clear_state_stack();
    require(state.position.state_stack[22].double_extensions == 0, "stale singular extension count");
    const auto slots = worker.engine->transposition_table.size();
    require(std::has_single_bit(slots) && slots <= DEFAULT_TT_SIZE * 1048576 / 24 &&
            slots * 2 > DEFAULT_TT_SIZE * 1048576 / 24, "TT mask cannot address its full allocation");
    worker.engine->max_depth = 3;
    played_history(worker);
    check_ep("4k3/8/8/3pP3/8/8/8/4K3 w -", "d6", true);
    check_ep("4r1k1/8/8/3pP3/8/8/8/4K3 w -", "d6", false);
    check_ep("4k3/8/8/4P3/8/8/8/4K3 w -", "d6", false);
    check_ep("2r3k1/8/8/2PpP3/8/8/8/2K5 w -", "d6", true);
    check_ep("4k3/8/8/8/3Pp3/8/8/4K3 b -", "d3", true);
    std::cout << "Repetition passed for played moves, search, resets, castling and en passant.\n";
}
