// Run via tests/quad_fp32_test.py. Decode the uploaded model and recompute from the board.
#include "position.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace {

constexpr size_t width = 512;
constexpr size_t bias_offset = 768 * width;
constexpr size_t head_offset = 769 * width;
constexpr size_t out_offset = 773 * width;
static_assert(ALTAIR_QUAD_FP32 == 1 && ALTAIR_QUAD_WIDTH == width);
static_assert(MATERIAL_OUTPUT_BUCKETS == 1 && KING_INPUT_BUCKETS == 1 && FILE_VIEWS == 2);
static_assert(std::endian::native == std::endian::little && sizeof(float) == 4 &&
              std::numeric_limits<float>::is_iec559);
static_assert(std::is_same_v<decltype(Accumulator<LAYER1_SIZE>::white)::value_type, double>);
static_assert(std::is_same_v<decltype(Accumulator<LAYER1_SIZE>::black)::value_type, double>);

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

class Reference {
    using Lanes = std::array<double, width>;
    std::vector<float> raw;

public:
    int positions = 0;
    bool truncated_up = false;
    bool truncated_down = false;

    explicit Reference(const char* path) : raw(out_offset + 1) {
        std::ifstream file(path, std::ios::binary);
        std::array<char, 8> magic;
        file.read(magic.data(), magic.size());
        check(file && std::string(magic.data(), magic.size()) == std::string("ALTQF32\0", 8),
              "invalid floating model header");
        file.read(reinterpret_cast<char*>(raw.data()), raw.size() * sizeof(float));
        check(file && file.peek() == EOF, "invalid floating model size");
    }

    void verify(Position& p) {
        auto& net = p.nnue_state;
        const Score first = net.evaluate(p, p.side);
        const auto& acc = *net.current_accumulator;
        check(!acc.pending, "unrealized move after evaluation");

        std::array<std::array<Lanes, 2>, 2> activated;
        for (int color = 0; color < 2; ++color) {
            for (int mirror = 0; mirror < 2; ++mirror) {
                Lanes sums;
                std::copy_n(raw.data() + bias_offset, width, sums.data());
                for (int sq = 0; sq < 64; ++sq) {
                    if (p.board[sq] == EMPTY) continue;
                    const int piece = (p.board[sq] + 6 * color) % 12;
                    const int rank = color ? 7 - sq / 8 : sq / 8;
                    const int file = mirror ? 7 - sq % 8 : sq % 8;
                    const auto offset = (piece * 64 + rank * 8 + file) * width;
                    for (size_t lane = 0; lane < width; ++lane) sums[lane] += raw[offset + lane];
                }
                const auto& actual = color == WHITE ? acc.white : acc.black;
                for (size_t lane = 0; lane < width; ++lane) {
                    if (actual[mirror * width + lane] != sums[lane]) {
                        throw std::runtime_error("wrong accumulator on visit " + std::to_string(positions) +
                                                 ", color " + std::to_string(color) +
                                                 ", mirror " + std::to_string(mirror) +
                                                 ", lane " + std::to_string(lane));
                    }
                    const double clipped = std::clamp(sums[lane], 0.0, 1.0);
                    activated[color][mirror][lane] = clipped * clipped;
                }
            }
        }

        for (int turn = 0; turn < 2; ++turn) {
            double dot = 0.0;
            for (int head = 0; head < 4; ++head) {
                const auto& values = activated[(turn + head % 2) % 2][head / 2];
                for (size_t lane = 0; lane < width; ++lane)
                    dot += values[lane] * raw[head_offset + head * width + lane];
            }
            const double scaled = (dot + raw[out_offset]) * 400.0;
            const Score expected = static_cast<Score>(scaled);
            const Score actual = net.evaluate(p, Color(turn));
            if (actual != expected || (p.side == turn && first != expected)) {
                throw std::runtime_error("wrong score on visit " + std::to_string(positions) +
                                         ", mover " + std::to_string(turn) +
                                         ": expected " + std::to_string(expected) +
                                         ", got " + std::to_string(actual));
            }
            truncated_up |= scaled - expected < -0.5;
            truncated_down |= scaled - expected > 0.5;
        }
        ++positions;
    }
};

void exercise(Reference& ref) {
    auto position = std::make_unique<Position>();
    auto& p = *position;
    auto test = [&](const std::string& fen, const std::string& moves, bool frc = false) {
        // Check immediate updates, single deferred deltas and chains of deferred deltas.
        for (int mode = 0; mode < 3; ++mode) {
            p.fischer_random_chess = frc;
            auto clock = p.set_fen(fen).fifty_move_counter;
            const auto hash = p.hash_key;
            ref.verify(p);

            std::istringstream sequence(moves);
            std::vector<Move> played;
            for (std::string uci; sequence >> uci;) {
                auto& state = p.state_stack[played.size()];
                p.set_state(state, clock);
                if (uci == "0000") {
                    p.make_null_move(state, clock);
                    played.push_back(NO_MOVE);
                } else {
                    Move move(p, uci);
                    check(move.get_uci(p) == uci && p.is_pseudo_legal(move) && p.make_move(move, state, clock),
                          "invalid move " + uci + " in " + fen);
                    p.update_nnue(state, mode != 0);
                    played.push_back(move);
                }
                if (mode != 2) ref.verify(p);
            }
            ref.verify(p);
            while (!played.empty()) {
                const auto move = played.back();
                played.pop_back();
                auto& state = p.state_stack[played.size()];
                if (move == NO_MOVE) p.undo_null_move(state, clock);
                else p.undo_move(move, state, clock);
                ref.verify(p);
            }
            check(p.hash_key == hash && p.nnue_state.accumulator_stack.size() == 1, "incomplete undo");
        }
    };

    test(std::string(START_FEN), "e2e4 c7c5 e4e5 d7d5 e5d6 d8d6");
    test(std::string(START_FEN), "e2e4 0000 g1f3 0000 d2d4");
    test("r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1", "e1c1 e8g8");
    test("4k3/8/8/8/8/8/8/5KR1 w G - 0 1", "f1g1", true);
    test("4k3/P7/8/8/8/8/8/4K3 w - - 0 1", "a7a8q");
    test("4k3/8/8/8/8/8/7p/4K1R1 b - - 0 1", "h2g1n");
}

} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected the uploaded floating model path");
    Reference ref(argv[1]);
    exercise(ref);
    check(ref.truncated_up && ref.truncated_down, "fixture missed signed truncation coverage");
    std::cout << ref.positions << " position visits passed for both movers and all " << 4 * width << " lanes.\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
