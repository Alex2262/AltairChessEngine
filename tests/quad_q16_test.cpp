// Run via tests/quad_q16_test.py. Recompute Q16 lanes and scores from the uploaded model and board.
#include "position.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <fstream>
#include <iostream>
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
constexpr int32_t one = int32_t{1} << 16;
constexpr int64_t output_denominator = int64_t{1} << 48;
static_assert(ALTAIR_QUAD_Q16 == 1 && ALTAIR_QUAD_WIDTH == width);
static_assert(MATERIAL_OUTPUT_BUCKETS == 1 && KING_INPUT_BUCKETS == 1 && FILE_VIEWS == 2);
static_assert(std::endian::native == std::endian::little);
static_assert(std::is_same_v<decltype(Accumulator<LAYER1_SIZE>::white)::value_type, int32_t>);
static_assert(std::is_same_v<decltype(Accumulator<LAYER1_SIZE>::black)::value_type, int32_t>);

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

class Reference {
    std::vector<int32_t> raw;

public:
    int positions = 0;
    bool truncated_up = false;
    bool truncated_down = false;

    explicit Reference(const char* path) : raw(out_offset + 1) {
        std::ifstream file(path, std::ios::binary);
        std::array<char, 8> magic{};
        file.read(magic.data(), magic.size());
        check(file && magic == std::array<char, 8>{'A', 'L', 'T', 'Q', 'Q', '1', '6', '\0'},
              "incorrect Q16 model header");
        file.read(reinterpret_cast<char*>(raw.data()), raw.size() * sizeof(int32_t));
        check(file && file.peek() == EOF, "incorrect Q16 model size");
    }

    void verify(Position& p, int extreme_sign = 0) {
        auto& net = p.nnue_state;
        const Score first = net.evaluate(p, p.side);
        const auto& acc = *net.current_accumulator;
        check(!acc.pending, "unrealized move after evaluation");

        // A legal board has at most 32 pieces. Each of the 2048 output terms is at most 2^49.
        const int64_t bias = int64_t(raw[out_offset]) * one * one;
        std::array<int64_t, 2> dots{bias, bias};
        for (int color = 0; color < 2; ++color) {
            for (int mirror = 0; mirror < 2; ++mirror) {
                std::array<int32_t, width> sums;
                std::copy_n(raw.data() + bias_offset, width, sums.data());
                for (int square = 0; square < 64; ++square) {
                    if (p.board[square] == EMPTY) continue;
                    const int piece = (p.board[square] + 6 * color) % 12;
                    const int rank = color ? 7 - square / 8 : square / 8;
                    const int file = mirror ? 7 - square % 8 : square % 8;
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
                    const int64_t clipped = std::clamp(sums[lane], int32_t{0}, one);
                    for (int turn = 0; turn < 2; ++turn) {
                        const int head = 2 * mirror + (turn != color);
                        dots[turn] += clipped * clipped * raw[head_offset + head * width + lane];
                    }
                }
            }
        }

        for (int turn = 0; turn < 2; ++turn) {
            // Widen independently of the evaluator to keep the scaled numerator exact at both extremes.
            const __int128 numerator = static_cast<__int128>(dots[turn]) * 400;
            const auto expected = static_cast<Score>(numerator / output_denominator);
            const auto remainder = numerator % output_denominator;
            truncated_up |= remainder < -output_denominator / 2;
            truncated_down |= remainder > output_denominator / 2;
            if (extreme_sign) {
                constexpr Score extreme_score = (4 * width * 2 + 2) * 400;
                check(expected == extreme_sign * extreme_score, "fixture missed the maximum Q16 score magnitude");
            }
            const Score actual = net.evaluate(p, Color(turn));
            if (actual != expected || (p.side == turn && first != expected)) {
                throw std::runtime_error("wrong score on visit " + std::to_string(positions) +
                                         ", mover " + std::to_string(turn) +
                                         ": expected " + std::to_string(expected) +
                                         ", got " + std::to_string(actual));
            }
        }
        ++positions;
    }
};

void exercise(Reference& ref, int extreme_sign) {
    auto position = std::make_unique<Position>();
    auto& p = *position;
    if (extreme_sign) {
        p.set_fen(std::string(START_FEN));
        ref.verify(p, extreme_sign);
        return;
    }

    auto test = [&](const std::string& fen, const char* moves, bool frc = false) {
        // Evaluate after each eager update, after each deferred update, or after the entire deferred chain.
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
    check(argc == 3, "expected the uploaded Q16 model path and extreme score sign");
    const auto sign = std::stoi(argv[2]);
    check(sign >= -1 && sign <= 1, "invalid extreme score sign");
    Reference ref(argv[1]);
    exercise(ref, sign);
    if (!sign) check(ref.truncated_up && ref.truncated_down, "fixture missed signed truncation coverage");
    std::cout << ref.positions << " Q16 position visits passed for both movers and all " << 4 * width << " lanes.\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
