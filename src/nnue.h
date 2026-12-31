
#pragma once

#include <iostream>
#include <cstring>
#include <array>
#include <span>
#include <vector>
#include <algorithm>
#include "constants.h"
#include "simd.h"

class Position;

inline constexpr size_t INPUT_SIZE = 768;
#if defined(ALTAIR_KING512)
inline constexpr size_t LAYER1_SIZE = 512;
inline constexpr size_t KING_INPUT_BUCKETS = 16;
inline constexpr size_t MATERIAL_OUTPUT_BUCKETS = 8;
#elif defined(ALTAIR_DUAL_WIDTH)
inline constexpr size_t LAYER1_SIZE = ALTAIR_DUAL_WIDTH;
inline constexpr size_t KING_INPUT_BUCKETS = 1;
inline constexpr size_t MATERIAL_OUTPUT_BUCKETS = 1;
#else
inline constexpr size_t LAYER1_SIZE = 1024;

inline constexpr size_t KING_INPUT_BUCKETS = 5;
inline constexpr size_t MATERIAL_OUTPUT_BUCKETS = 8;
#endif
inline constexpr int    MATERIAL_OUTPUT_BUCKET_DIVISOR = 32 / MATERIAL_OUTPUT_BUCKETS;

inline constexpr int16_t CRELU_MIN = 0;

inline constexpr Score SCALE = 400;

inline constexpr int16_t QA = 255;
inline constexpr int16_t QB = 64;

inline constexpr int16_t QAB = QA * QB;

inline const auto CRELU_MIN_VEC = SIMD::get_int16_vec(CRELU_MIN);
inline const auto QA_VEC        = SIMD::get_int16_vec(QA);

#ifdef ALTAIR_KING512
inline constexpr auto KING_BUCKET_MAP = [] {
    std::array<int, 64> buckets{};
    for (int square = 0; square < 64; ++square) {
        const int file = square % 8;
        const int rank = square / 8;
        const int folded_file = std::min(file, 7 - file);
        const int bucket = rank == 0 ? folded_file : (rank == 1 ? 4 : 6) + folded_file / 2;
        // The mirrored rows have their own refresh cache entries.
        buckets[square] = bucket + (file >= 4 ? 8 : 0);
    }
    return buckets;
}();
#else
inline constexpr int KING_BUCKET_MAP[64] = {
#ifndef ALTAIR_DUAL_WIDTH
        0, 0, 0, 1, 1, 2, 2, 2,
        0, 0, 1, 1, 1, 1, 2, 2,
        0, 3, 3, 3, 4, 4, 4, 2,
        3, 3, 3, 3, 4, 4, 4, 4,
        3, 3, 3, 3, 4, 4, 4, 4,
        3, 3, 3, 3, 4, 4, 4, 4,
        3, 3, 3, 3, 4, 4, 4, 4,
        3, 3, 3, 3, 4, 4, 4, 4,
#endif
};
#endif

struct alignas(64) NNUE_Params {
    NNUE_Params();

    std::array<int16_t, KING_INPUT_BUCKETS * INPUT_SIZE * LAYER1_SIZE> feature_weights;
    std::array<int16_t, LAYER1_SIZE> feature_bias;
    std::array<int16_t, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> output_weights;
    std::array<int16_t, MATERIAL_OUTPUT_BUCKETS> output_bias;
#ifdef ALTAIR_THREAT512
    alignas(64) std::array<int16_t, (QUEEN + 1) * N_SQUARES * LAYER1_SIZE> threat_weights;
#endif
};

extern const NNUE_Params nnue_parameters;

template <size_t hidden_size>
struct alignas(64) Accumulator {

    std::array<int, 2> king_buckets {0, 0};


    // Avoid zero-filling a frame before overwriting its entire payload.
    Accumulator() noexcept {}
    // [output white, output black] for added, removed and optional victim.
    std::array<std::pair<size_t,size_t>,3> delta;
    unsigned pending = 0;

    alignas(64) std::array<int16_t, hidden_size> white;
    std::array<int16_t, hidden_size> black;

    inline void init(std::span<const int16_t, hidden_size> bias) {
        std::memcpy(white.data(), bias.data(), bias.size_bytes());
        std::memcpy(black.data(), bias.data(), bias.size_bytes());
    }

    inline void init_side(std::span<const int16_t, hidden_size> bias, Color color) {
        std::memcpy(color == WHITE ? white.data() : black.data(),
                    bias.data(),
                    bias.size_bytes());
    }
};

constexpr int32_t screlu(int16_t x) {
    const auto clipped = std::clamp<int16_t>(static_cast<int16_t>(x), CRELU_MIN, QA);
    return clipped * clipped;
}

class NNUE_State {
public:
    explicit NNUE_State() {
        accumulator_stack.reserve(TOTAL_MAX_DEPTH + MAX_GAME_LENGTH);
    }

    ~NNUE_State() = default;

    std::vector<Accumulator<LAYER1_SIZE>> accumulator_stack{};
    Accumulator<LAYER1_SIZE> *current_accumulator{};


    // Each lane is assigned exactly once. The narrowed result preserves
    // the low 16 bits of the original sequence of non-saturating updates.
    template <bool Capture>
    static inline void update_vec(int16_t* __restrict dst, const int16_t* __restrict src,
                                  const int16_t* add, const int16_t* sub, const int16_t* victim) {
        for (size_t i = 0; i < LAYER1_SIZE; ++i) {
            int v = src[i] + add[i] - sub[i];
            if constexpr (Capture) v -= victim[i];
            dst[i] = static_cast<int16_t>(v);
        }
    }

    template <bool Capture>
    static inline void realize(Accumulator<LAYER1_SIZE>* acc) {
        const auto w = nnue_parameters.feature_weights.data();
        const auto& [d, s, v] = acc->delta;
        update_vec<Capture>(acc->white.data(), acc[-1].white.data(),
                            w+d.first*LAYER1_SIZE, w+s.first*LAYER1_SIZE,
                            Capture ? w+v.first*LAYER1_SIZE : nullptr);
        update_vec<Capture>(acc->black.data(), acc[-1].black.data(),
                            w+d.second*LAYER1_SIZE, w+s.second*LAYER1_SIZE,
                            Capture ? w+v.second*LAYER1_SIZE : nullptr);
        acc->pending = 0;
    }

    inline void materialize() const {
        auto a = current_accumulator;
        if (!a->pending) return;
        while (a[-1].pending) --a;
        for (;;) {
            if (a->pending == 1) realize<false>(a); else realize<true>(a);
            if (a == current_accumulator) break;
            ++a;
        }
    }

    // A private refresh cache per side and king region, populated on first use.
    struct alignas(64) Refresh {
        std::array<int16_t,LAYER1_SIZE> values{};
        uint64_t old[12]{};
        bool ready=false;
    };
    std::array<std::array<Refresh,KING_INPUT_BUCKETS>,2> refresh;
    void push();
    void pop();

    void reset_side(const Position& position, Color color);

    Score evaluate(const Position& position, Color color) const;

    std::pair<size_t, size_t> get_feature_indices(Piece piece, Square sq);

    static int32_t screlu_flatten(const std::array<int16_t, LAYER1_SIZE> &our,
                                  const std::array<int16_t, LAYER1_SIZE> &opp,
                                  const std::array<int16_t, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> &weights,
                                  int output_bucket);

    static int32_t screlu_flatten_simd(const std::array<int16_t, LAYER1_SIZE> &our,
                                       const std::array<int16_t, LAYER1_SIZE> &opp,
                                       const std::array<int16_t, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> &weights,
                                       int output_bucket);

    void reset_nnue(const Position& position);

    template <bool Activate>
    inline void update_feature(Piece piece, Square square) {
        const auto [white_idx, black_idx] = get_feature_indices(piece, square);

        if constexpr (Activate) {
            activate_all(current_accumulator->white, white_idx * LAYER1_SIZE);
            activate_all(current_accumulator->black, black_idx * LAYER1_SIZE);
        }

        else {
            deactivate_all(current_accumulator->white, white_idx * LAYER1_SIZE);
            deactivate_all(current_accumulator->black, black_idx * LAYER1_SIZE);
        }
    }

    template <bool Activate>
    inline void update_feature_side(Piece piece, Square square, Color color) {
        const auto [white_idx, black_idx] = get_feature_indices(piece, square);

        auto& accumulator = color == WHITE ? current_accumulator->white : current_accumulator->black;
        const auto index = color == WHITE ? white_idx : black_idx;

        if constexpr (Activate) {
            activate_all(accumulator, index * LAYER1_SIZE);
        }

        else {
            deactivate_all(accumulator, index * LAYER1_SIZE);
        }
    }

    static inline void activate_all(std::array<int16_t, LAYER1_SIZE>& input, size_t offset) {
        for (size_t i = 0; i < LAYER1_SIZE; ++i) input[i] +=
                nnue_parameters.feature_weights[offset + i];
    }

    static inline void deactivate_all(std::array<int16_t, LAYER1_SIZE>& input, size_t offset) {
        for (size_t i = 0; i < LAYER1_SIZE; ++i) input[i] -=
                nnue_parameters.feature_weights[offset + i];
    }
};
