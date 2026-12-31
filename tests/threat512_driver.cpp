#include "position.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

int main() {
    auto position = std::make_unique<Position>();
    auto reset = std::make_unique<Position>();
    std::vector<State> history;
    Ply clock = 0;
    for (std::string command; std::getline(std::cin, command);) {
        if (command.starts_with("position ")) {
            clock = position->set_fen(command.substr(9)).fifty_move_counter;
            history.clear();
        } else if (command == "null") {
            position->set_state(history.emplace_back(), clock);
            position->make_null_move(history.back(), clock);
        } else if (command.starts_with("move ")) {
            auto uci = command.substr(5);
            const Move move(*position, uci);
            position->set_state(history.emplace_back(), clock);
            if (!position->make_move(move, history.back(), clock)) throw std::runtime_error(command);
            position->update_nnue(history.back(), true);
        } else if (command == "undo") {
            auto& state = history.back();
            if (state.move == NO_INFORMATIVE_MOVE) position->undo_null_move(state, clock);
            else position->undo_move(state.move.normal_move(), state, clock);
            history.pop_back();
        } else if (command == "eval") {
            const auto score = position->nnue_state.evaluate(*position, position->side);
            reset->set_fen(position->get_fen(clock));
            const auto& current = *position->nnue_state.current_accumulator;
            const auto& fresh = *reset->nnue_state.current_accumulator;
            if (current.pending || current.white != fresh.white || current.black != fresh.black ||
                current.king_buckets != fresh.king_buckets)
                throw std::runtime_error("Cached base accumulator mismatch");
            std::cout << score << '\n';
        } else throw std::runtime_error(command);
    }
}
