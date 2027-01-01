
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
#if defined(ALTAIR_DUAL_WIDTH) || defined(ALTAIR_QUAD_WIDTH)
#ifdef ALTAIR_QUAD_WIDTH
inline constexpr size_t LAYER1_SIZE = 2 * ALTAIR_QUAD_WIDTH;
#else
inline constexpr size_t LAYER1_SIZE = ALTAIR_DUAL_WIDTH;
#endif
inline constexpr size_t KING_INPUT_BUCKETS = 1;
inline constexpr size_t MATERIAL_OUTPUT_BUCKETS = 1;
#else
inline constexpr size_t LAYER1_SIZE = 1024;

inline constexpr size_t KING_INPUT_BUCKETS = 5;
inline constexpr size_t MATERIAL_OUTPUT_BUCKETS = 8;
#endif
inline constexpr int    MATERIAL_OUTPUT_BUCKET_DIVISOR = 32 / MATERIAL_OUTPUT_BUCKETS;

// One feature table. Each perspective stores its ordinary and, for Quad,
// file-reflected sums contiguously so both use the existing readout kernels.
#ifdef ALTAIR_QUAD_WIDTH
inline constexpr size_t FEATURE_WIDTH = ALTAIR_QUAD_WIDTH;
#else
inline constexpr size_t FEATURE_WIDTH = LAYER1_SIZE;
#endif
inline constexpr size_t FILE_VIEWS = LAYER1_SIZE / FEATURE_WIDTH;

inline constexpr int16_t CRELU_MIN = 0;

inline constexpr Score SCALE = 400;

inline constexpr int16_t QA = 255;
inline constexpr int16_t QB = 64;

inline constexpr int16_t QAB = QA * QB;

inline const auto CRELU_MIN_VEC = SIMD::get_int16_vec(CRELU_MIN);
inline const auto QA_VEC        = SIMD::get_int16_vec(QA);

inline constexpr int KING_BUCKET_MAP[64] = {
#if !defined(ALTAIR_DUAL_WIDTH) && !defined(ALTAIR_QUAD_WIDTH)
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

#ifdef ALTAIR_QUAD_FP32
// Keep the trained weights verbatim. Wider incremental sums avoid drift
// when the same position is reached through different move sequences.
static_assert(FILE_VIEWS == 2 && FEATURE_WIDTH == 512 && sizeof(float) == 4);
using NetWeight = float;
using NetSum = double;
#elif defined(ALTAIR_QUAD_Q16)
static_assert(FILE_VIEWS == 2 && FEATURE_WIDTH == 512 && MATERIAL_OUTPUT_BUCKETS == 1);
using NetWeight = int32_t;
using NetSum = int32_t;
#else
using NetWeight = int16_t;
using NetSum = int16_t;
#endif

struct alignas(64) NNUE_Params {
    std::array<NetWeight, KING_INPUT_BUCKETS * INPUT_SIZE * FEATURE_WIDTH> feature_weights;
    std::array<NetWeight, FEATURE_WIDTH> feature_bias;
    std::array<NetWeight, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> output_weights;
    std::array<NetWeight, MATERIAL_OUTPUT_BUCKETS> output_bias;
};

extern const NNUE_Params nnue_parameters;

// The low three bits of a row index encode the file. Reflect before
// multiplying by the stride, including for widths that are not powers of two.
inline const NetWeight* feature_row(size_t index, size_t view) {
    return nnue_parameters.feature_weights.data() + (index ^ (7 * view)) * FEATURE_WIDTH;
}

inline void init_features(std::array<NetSum, LAYER1_SIZE>& dst) {
    for (size_t view = 0; view < FILE_VIEWS; ++view)
        std::copy_n(nnue_parameters.feature_bias.data(), FEATURE_WIDTH, dst.data() + view * FEATURE_WIDTH);
}

template <size_t hidden_size>
struct alignas(64) Accumulator {

    std::array<int, 2> king_buckets {0, 0};


    // Avoid zero-filling a frame before overwriting its entire payload.
    Accumulator() noexcept {}
    // [output white, output black] for added, removed and optional victim.
    std::array<std::pair<size_t,size_t>,3> delta;
    unsigned pending = 0;

    alignas(64) std::array<NetSum, hidden_size> white;
    std::array<NetSum, hidden_size> black;

    inline void init() {
        init_features(white);
        init_features(black);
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


    // Integer lanes promote to int, floating lanes to double.
    template <bool Capture>
    static inline void update_vec(NetSum* __restrict dst, const NetSum* __restrict src,
                                  const NetWeight* add, const NetWeight* sub, const NetWeight* victim) {
        for (size_t i = 0; i < FEATURE_WIDTH; ++i) {
            auto v = src[i] + add[i] - sub[i];
            if constexpr (Capture) v -= victim[i];
            dst[i] = static_cast<NetSum>(v);
        }
    }

    template <bool Capture>
    static inline void realize(Accumulator<LAYER1_SIZE>* acc) {
        const auto& [d, s, v] = acc->delta;
        for (size_t view = 0; view < FILE_VIEWS; ++view) {
            const size_t off = view * FEATURE_WIDTH;
            update_vec<Capture>(acc->white.data()+off, acc[-1].white.data()+off,
                                feature_row(d.first,view), feature_row(s.first,view),
                                Capture ? feature_row(v.first,view) : nullptr);
            update_vec<Capture>(acc->black.data()+off, acc[-1].black.data()+off,
                                feature_row(d.second,view), feature_row(s.second,view),
                                Capture ? feature_row(v.second,view) : nullptr);
        }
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
        std::array<NetSum,LAYER1_SIZE> values{};
        uint64_t old[12]{};
        bool ready=false;
    };
    std::array<std::array<Refresh,KING_INPUT_BUCKETS>,2> refresh;
    void push();
    void pop();

    void reset_side(const Position& position, Color color);

    Score evaluate(const Position& position, Color color) const;

    std::pair<size_t, size_t> get_feature_indices(Piece piece, Square sq);

#if !defined(ALTAIR_QUAD_FP32) && !defined(ALTAIR_QUAD_Q16)
    static int32_t screlu_flatten(const std::array<int16_t, LAYER1_SIZE> &our,
                                  const std::array<int16_t, LAYER1_SIZE> &opp,
                                  const std::array<int16_t, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> &weights,
                                  int output_bucket);

    static int32_t screlu_flatten_simd(const std::array<int16_t, LAYER1_SIZE> &our,
                                       const std::array<int16_t, LAYER1_SIZE> &opp,
                                       const std::array<int16_t, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> &weights,
                                       int output_bucket);

#endif
    void reset_nnue(const Position& position);

    template <bool Activate>
    inline void update_feature(Piece piece, Square square) {
        const auto [white_idx, black_idx] = get_feature_indices(piece, square);

        change_row<Activate>(current_accumulator->white, white_idx);
        change_row<Activate>(current_accumulator->black, black_idx);
    }

    template <bool Activate>
    inline void update_feature_side(Piece piece, Square square, Color color) {
        const auto [white_idx, black_idx] = get_feature_indices(piece, square);

        auto& accumulator = color == WHITE ? current_accumulator->white : current_accumulator->black;
        const auto index = color == WHITE ? white_idx : black_idx;

        change_row<Activate>(accumulator, index);
    }

    template <bool Activate>
    static inline void change_row(std::array<NetSum, LAYER1_SIZE>& input, size_t index) {
        for (size_t view = 0; view < FILE_VIEWS; ++view) {
            auto* dst = input.data() + view * FEATURE_WIDTH;
            const auto* row = feature_row(index, view);
            for (size_t i = 0; i < FEATURE_WIDTH; ++i) {
                if constexpr (Activate) dst[i] += row[i];
                else dst[i] -= row[i];
            }
        }
    }
};
