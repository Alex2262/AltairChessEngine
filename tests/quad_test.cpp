// Run via tests/quad_test.py. Read the compact upload independently of the engine.
#include "position.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr size_t width = LAYER1_SIZE / 2;
static_assert(MATERIAL_OUTPUT_BUCKETS == 1 && KING_INPUT_BUCKETS == 1);
#ifdef ALTAIR_QUAD_WIDTH
static_assert(width == ALTAIR_QUAD_WIDTH && FILE_VIEWS == 2);
#ifdef ALTAIR_QUAD_BYTE_FEATURES
static_assert(sizeof(NNUE_Params::feature_weights) == 768 * width);
#else
static_assert(sizeof(NNUE_Params::feature_weights) == 768 * width * sizeof(int16_t));
#endif
#else
static_assert(LAYER1_SIZE == ALTAIR_DUAL_WIDTH && FILE_VIEWS == 1);
static_assert(sizeof(NNUE_Params::feature_weights) == 1536 * width * sizeof(int16_t));
#endif

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

class Reference {
    std::vector<int16_t> raw;
    std::array<size_t, width> original_channel;
    int wide_sign;

public:
    int positions = 0;

    Reference(const char* path, int wide_sign, const char* order)
        : raw(773 * width + 1), wide_sign(wide_sign) {
        std::ifstream file(path, std::ios::binary);
        file.read(reinterpret_cast<char*>(raw.data()), raw.size() * sizeof(int16_t));
        check(file && file.peek() == EOF, "incorrect compact weight file");
#ifdef ALTAIR_QUAD_MIXED_FEATURES
        check(order != nullptr, "expected original channel order for the mixed fixture");
        std::istringstream channels(order);
        std::array<bool, width> seen{};
        for (auto& channel : original_channel) {
            check(bool(channels >> channel) && channel < width && !seen[channel],
                  "invalid fixture channel permutation");
            seen[channel] = true;
        }
        std::string extra;
        check(!(channels >> extra), "extra entries in fixture channel permutation");
#else
        check(order == nullptr, "unexpected channel permutation for a uniform fixture");
        for (size_t i = 0; i < width; ++i) original_channel[i] = i;
#endif
    }

    void verify(Position& p) {
        auto& net = p.nnue_state;
        const auto first = net.evaluate(p, p.side);
        const auto& acc = *net.current_accumulator;
        check(!acc.pending, "unrealized move after evaluation");

        int64_t total[2] = {};
        for (int color = 0; color < 2; ++color) {
            for (int mirror = 0; mirror < 2; ++mirror) {
                std::array<int32_t, width> sums;
                std::copy_n(raw.data() + 768 * width, width, sums.data());
                for (int sq = 0; sq < 64; ++sq) {
                    if (p.board[sq] == EMPTY) continue;
                    const int piece = (p.board[sq] + 6 * color) % 12;
                    const int rank = color ? 7 - sq / 8 : sq / 8;
                    const int file = mirror ? 7 - sq % 8 : sq % 8;
                    const auto offset = (piece * 64 + rank * 8 + file) * width;
                    for (size_t i = 0; i < width; ++i) sums[i] += raw[offset + i];
                }
                const auto& lanes = color ? acc.black : acc.white;
                for (size_t i = 0; i < width; ++i) {
                    const size_t original = original_channel[i];
                    if (lanes[mirror * width + i] != sums[original])
                        throw std::runtime_error("incorrect accumulator at visit " + std::to_string(positions));
                    const int64_t x = std::clamp(sums[original], 0, 255);
                    for (int turn = 0; turn < 2; ++turn) {
                        // Compact file order is mover, opponent, mirrored mover, mirrored opponent.
                        const int head = 2 * mirror + (turn != color);
                        total[turn] += x * x * raw[(769 + head) * width + original];
                    }
                }
            }
        }

        for (int turn = 0; turn < 2; ++turn) {
            if (wide_sign > 0)
                check(total[turn] > std::numeric_limits<int32_t>::max(), "fixture missed positive overflow");
            if (wide_sign < 0)
                check(total[turn] < std::numeric_limits<int32_t>::min(), "fixture missed negative overflow");

            const auto dot_over_qa = total[turn] / 255;
            const auto& our = turn == WHITE ? acc.white : acc.black;
            const auto& opp = turn == WHITE ? acc.black : acc.white;
            if (NNUE_State::screlu_flatten(our, opp, nnue_parameters.output_weights, 0) != dot_over_qa)
                throw std::runtime_error("incorrect scalar dot product at visit " + std::to_string(positions));
            if constexpr (SIMD::ARCH != SIMD::Arch::AUTO &&
                          LAYER1_SIZE % std::max<size_t>(1, SIMD::REGISTER_SIZE) == 0) {
                if (NNUE_State::screlu_flatten_simd(our, opp, nnue_parameters.output_weights, 0) != dot_over_qa)
                    throw std::runtime_error("incorrect SIMD dot product at visit " + std::to_string(positions));
            }

            const auto score = (dot_over_qa + raw.back()) * 400 / (255 * 64);
            if (net.evaluate(p, Color(turn)) != score || (p.side == turn && first != score))
                throw std::runtime_error("incorrect score at visit " + std::to_string(positions));
        }
        ++positions;
    }
};

void verify_refresh(Position& p) {
    auto& net = p.nnue_state;
    const auto white = net.current_accumulator->white;
    const auto black = net.current_accumulator->black;
    net.reset_side(p, WHITE);
    net.reset_side(p, BLACK);
    check(net.current_accumulator->white == white && net.current_accumulator->black == black,
          "incorrect refreshed accumulator");
}

void exercise(Reference& ref) {
    auto position = std::make_unique<Position>();
    auto& p = *position;
    auto test = [&](std::string fen, std::string moves, bool frc = false) {
        // Eager, deferred at each ply, and multiple pending deltas before a read.
        for (int mode = 0; mode < 3; ++mode) {
            p.fischer_random_chess = frc;
            auto clock = p.set_fen(fen).fifty_move_counter;
            const auto hash = p.hash_key;
            ref.verify(p);
            if (mode == 0) verify_refresh(p);

            std::istringstream sequence(moves);
            std::vector<Move> played;
            for (std::string text; sequence >> text;) {
                auto& state = p.state_stack[played.size()];
                p.set_state(state, clock);
                if (text == "0000") {
                    p.make_null_move(state, clock);
                    played.push_back(NO_MOVE);
                } else {
                    Move move(p, text);
                    check(move.get_uci(p) == text && p.is_pseudo_legal(move) && p.make_move(move, state, clock),
                          "bad move " + text + " in " + fen);
                    p.update_nnue(state, mode != 0);
                    played.push_back(move);
                }
                if (mode != 2) ref.verify(p);
                if (mode == 0) verify_refresh(p);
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
            check(p.hash_key == hash && p.nnue_state.accumulator_stack.size() == 1, "failed undo");
        }
    };

    test(std::string(START_FEN), "e2e4 a7a6 e4e5 f7f5 e5f6");
    test(std::string(START_FEN), "e2e4 c7c5 e4e5 d7d5 e5d6 d8d6");
    test(std::string(START_FEN), "g1f3 g8f6 g2g3 g7g6 f1g2 f8g7 e1g1 e8g8");
    test(std::string(START_FEN), "e2e4 0000 g1f3 0000 d2d4");
    test("r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1", "e1c1 e8g8");
    test("4k3/8/8/8/8/8/8/5KR1 w G - 0 1", "f1g1", true);
    test("2rk4/8/8/8/8/8/8/4K3 b c - 0 1", "d8c8", true);
    test("4k3/8/8/8/8/8/8/6KR w H - 0 1", "g1h1", true);
    test("4k3/8/8/8/8/8/8/4KR2 w F - 0 1", "e1f1", true);
    for (char promote : std::string("qrbn")) {
        test("4k3/P7/8/8/8/8/8/4K3 w - - 0 1", std::string("a7a8") + promote);
        test("1r2k3/P7/8/8/8/8/8/4K3 w - - 0 1", std::string("a7b8") + promote);
        test("4k3/8/8/8/8/8/7p/4K1R1 b - - 0 1", std::string("h2g1") + promote);
    }
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 3 || argc == 4, "expected compact weight path, overflow sign, and optional channel order");
    Reference ref(argv[1], std::stoi(argv[2]), argc == 4 ? argv[3] : nullptr);
    exercise(ref);
    check(ref.positions == 336, "missing checks");
    std::cout << ref.positions << " positions passed, both movers and all " << 4 * width << " lanes.\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
