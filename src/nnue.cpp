//
// Created by Alexander Tian on 6/16/23.
//

#include <iostream>
#include "nnue.h"
#include "position.h"

#ifdef _MSC_VER
#undef _MSC_VER
#endif

#include "incbin.h"

#include <cstddef>
#include <cstdlib>
#include <type_traits>

// Quad512 has up to 2048 terms. A lane of at most 256 terms fits
// int32 (256 * 255^2 * 128), but the horizontal sum may not.
using HeadSum = std::conditional_t<FILE_VIEWS == 2, int64_t, int32_t>;
static_assert(FILE_VIEWS != 2 || (FEATURE_WIDTH <= 512 && QA == 255));

#ifndef ALTAIR_EVALFILE
#define ALTAIR_EVALFILE ALTAIR_SRC_DIR "ceres-net.bin"
#endif
INCBIN(nnue, ALTAIR_EVALFILE);

// Raw files can omit the trailing alignment padding. Read only the payload.
const NNUE_Params nnue_parameters = [] {
    NNUE_Params p;
    constexpr size_t bytes = offsetof(NNUE_Params, output_bias) + sizeof(p.output_bias);
    if (gnnueSize != bytes && gnnueSize != sizeof(p)) std::abort();
    std::memcpy(&p, gnnueData, bytes);
    if constexpr (FILE_VIEWS == 2) {
        // Compact head order [us, them, mirrored us, mirrored them] becomes
        // [us, mirrored us, them, mirrored them]. The table stays compact.
        auto* w = p.output_weights.data();
        std::swap_ranges(w + FEATURE_WIDTH, w + 2 * FEATURE_WIDTH, w + 2 * FEATURE_WIDTH);
    }
    if constexpr (MATERIAL_OUTPUT_BUCKETS > 1) {
        const auto heads = p.output_weights;
        for (size_t i = 0; i < 2 * LAYER1_SIZE; ++i)
            for (size_t j = 0; j < MATERIAL_OUTPUT_BUCKETS; ++j)
                p.output_weights[j * 2 * LAYER1_SIZE + i] = heads[i * MATERIAL_OUTPUT_BUCKETS + j];
    }
    return p;
}();

#if defined(__ARM_FEATURE_MATMUL_INT8) && !defined(ALTAIR_QUAD_FP32) && !defined(ALTAIR_QUAD_Q16)
namespace {
struct alignas(64) Head8 {
    bool valid = QA == 255 && CRELU_MIN == 0 && LAYER1_SIZE % 16 == 0;
    alignas(64) std::array<int8_t, LAYER1_SIZE*2*MATERIAL_OUTPUT_BUCKETS> data;
    Head8() {
        for (size_t i=0; i<data.size(); ++i) {
            auto x = nnue_parameters.output_weights[i];
            if (x < -128 || x > 127) valid = false;
            data[i] = static_cast<int8_t>(x);
        }
    }
};
const Head8 compact;

inline HeadSum flatten8(const int16_t* features, const int8_t* w) {
    using namespace SIMD;
    int32x4_t lo = vdupq_n_s32(0), hi = lo;
    #pragma clang loop unroll_count(4)
    for (size_t i=0; i<LAYER1_SIZE; i+=16) {
        auto x = vld1q_s16(features+i);
        auto y = vld1q_s16(features+i+8);
        auto u = vqmovun_high_s16(vqmovun_s16(x), y);
        auto p = vreinterpretq_u8_u16(vmull_u8(vget_low_u8(u), vget_low_u8(u)));
        auto q = vreinterpretq_u8_u16(vmull_high_u8(u,u));
        const auto weight = vld1q_s8(w+i);
        lo = vusdotq_s32(lo, vuzp1q_u8(p,q), weight);
        hi = vusdotq_s32(hi, vuzp2q_u8(p,q), weight);
    }
    const auto lanes = vaddq_s32(lo,vshlq_n_s32(hi,8));
    if constexpr (FILE_VIEWS == 2) return vaddlvq_s32(lanes);
    return vaddvq_s32(lanes);
}
} // namespace
#endif


void NNUE_State::push() {
    accumulator_stack.push_back(*current_accumulator);
    current_accumulator = &accumulator_stack.back();
}

void NNUE_State::pop() {
    accumulator_stack.pop_back();
    current_accumulator = &accumulator_stack.back();
}


void NNUE_State::reset_side(const Position& position, Color color) {
    auto& row = refresh[color][current_accumulator->king_buckets[color]];
    if (!row.ready) {
        init_features(row.values);
        row.ready = true;
    }
    for (int p=0; p<12; ++p) {
        auto needed = position.pieces[p], prior = row.old[p];
        if (prior == needed) continue;
        row.old[p] = needed;
        auto add = needed & ~prior, rem = prior & ~needed;
        const auto index = [&](Square sq) {
            auto [w, b] = get_feature_indices(Piece(p),sq);
            return color == WHITE ? w : b;
        };
        while (add) change_row<true>(row.values,index(poplsb(add)));
        while (rem) change_row<false>(row.values,index(poplsb(rem)));
    }
    auto& dst=color==WHITE?current_accumulator->white:current_accumulator->black;
    dst=row.values;

}



#ifdef ALTAIR_QUAD_Q16
Score NNUE_State::evaluate(const Position&, Color color) const {
    constexpr int32_t one = 1 << 16;
    constexpr int64_t unit = int64_t{one} * one * one;
    materialize();
    const auto& us = color == WHITE ? current_accumulator->white : current_accumulator->black;
    const auto& them = color == WHITE ? current_accumulator->black : current_accumulator->white;
    const auto& w = nnue_parameters.output_weights;
    // Parameters are bounded by 2 * one. The 2048 products sum to
    // at most 2^60 in magnitude, plus at most 2^49 for the bias.
    int64_t dot = int64_t{nnue_parameters.output_bias[0]} * one * one;
    for (size_t i = 0; i < LAYER1_SIZE; ++i) {
        const int64_t x = std::clamp(us[i], int32_t{0}, one);
        const int64_t y = std::clamp(them[i], int32_t{0}, one);
        dot += x * x * w[i] + y * y * w[LAYER1_SIZE + i];
    }
    // Multiplying the entire dot by 400 can overflow. Quotient and
    // signed remainder preserve truncation toward zero for both signs.
    return static_cast<Score>((dot / unit) * SCALE + (dot % unit) * SCALE / unit);
}
#elif defined(ALTAIR_QUAD_FP32)
// Keep the same reduction order across hosts. The engine score is the
// only integer conversion in this path, after the entire floating dot.
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("fp-contract=off")))
#endif
Score NNUE_State::evaluate(const Position&, Color color) const {
#ifdef __clang__
    #pragma clang fp contract(off)
#endif
    materialize();
    const auto& us = color == WHITE ? current_accumulator->white : current_accumulator->black;
    const auto& them = color == WHITE ? current_accumulator->black : current_accumulator->white;
    const auto& w = nnue_parameters.output_weights;
    constexpr size_t lanes = 8;
    static_assert(LAYER1_SIZE % lanes == 0);
    std::array<double, lanes> partial{};
    for (size_t i = 0; i < LAYER1_SIZE; i += lanes) {
        for (size_t j = 0; j < lanes; ++j) {
            const double x = std::clamp(us[i+j], 0.0, 1.0);
            const double y = std::clamp(them[i+j], 0.0, 1.0);
            partial[j] += x * x * w[i+j] + y * y * w[LAYER1_SIZE+i+j];
        }
    }
    double value = nnue_parameters.output_bias[0];
    for (double lane : partial) value += lane;
    return static_cast<Score>(value * SCALE);
}
#else
#ifdef __ARM_NEON
namespace {
template <bool Capture>
inline auto coupled_side(int16_t* __restrict dst, const int16_t* parent,
                             const int16_t* add, const int16_t* sub, const int16_t* victim,
                             const int16_t* weight) {

#ifdef __ARM_FEATURE_MATMUL_INT8
    if (compact.valid) {
        using namespace SIMD;
        const auto* w=compact.data.data() + (weight-nnue_parameters.output_weights.data());
        int32x4_t lo = vdupq_n_s32(0), hi = lo;
#if defined(__clang__) && defined(ALTAIR_QUAD_WIDTH) && ALTAIR_QUAD_WIDTH == 64
        #pragma clang loop unroll(full)
#else
        #pragma clang loop unroll_count(2)
#endif
        for(size_t i=0;i<FEATURE_WIDTH;i+=16) {
            auto x = vsubq_s16(vaddq_s16(vld1q_s16(parent+i), vld1q_s16(add+i)), vld1q_s16(sub+i));
            auto y = vsubq_s16(vaddq_s16(vld1q_s16(parent+i+8), vld1q_s16(add+i+8)), vld1q_s16(sub+i+8));
            if constexpr (Capture) {
                x = vsubq_s16(x, vld1q_s16(victim+i));
                y = vsubq_s16(y, vld1q_s16(victim+i+8));
            }
            vst1q_s16(dst+i,x);
            vst1q_s16(dst+i+8,y);
            auto u = vqmovun_high_s16(vqmovun_s16(x), y);
            auto p = vreinterpretq_u8_u16(vmull_u8(vget_low_u8(u), vget_low_u8(u)));
            auto q = vreinterpretq_u8_u16(vmull_high_u8(u,u));
            const auto weight8 = vld1q_s8(w+i);
            lo = vusdotq_s32(lo, vuzp1q_u8(p,q), weight8);
            hi = vusdotq_s32(hi, vuzp2q_u8(p,q), weight8);
        }
        return vaddq_s32(lo,vshlq_n_s32(hi,8));
    }
#endif
    using namespace SIMD;
    int32x4_t a = vdupq_n_s32(0), b = a, c = a, d = a;
    const auto zero = vdupq_n_s16(0);
    const auto cap = vdupq_n_s16(QA);
    static_assert(FEATURE_WIDTH % 16 == 0);
    #pragma clang loop unroll_count(2)
    for (size_t i=0; i<FEATURE_WIDTH; i+=16) {
        auto x = vsubq_s16(vaddq_s16(vld1q_s16(parent+i), vld1q_s16(add+i)), vld1q_s16(sub+i));
        auto y = vsubq_s16(vaddq_s16(vld1q_s16(parent+i+8), vld1q_s16(add+i+8)), vld1q_s16(sub+i+8));
        if constexpr (Capture) {
            x = vsubq_s16(x, vld1q_s16(victim+i));
            y = vsubq_s16(y, vld1q_s16(victim+i+8));
        }
        vst1q_s16(dst+i,x);
        vst1q_s16(dst+i+8,y);
        x = vminq_s16(vmaxq_s16(x,zero),cap);
        y = vminq_s16(vmaxq_s16(y,zero),cap);
        const auto xw = vmulq_s16(x, vld1q_s16(weight+i));
        const auto yw = vmulq_s16(y, vld1q_s16(weight+i+8));
        a = vmlal_s16(a,vget_low_s16(x),vget_low_s16(xw));
        b = vmlal_high_s16(b,x,xw);
        c = vmlal_s16(c,vget_low_s16(y),vget_low_s16(yw));
        d = vmlal_high_s16(d,y,yw);
    }
    return vaddq_s32(vaddq_s32(a,b),vaddq_s32(c,d));
}

template<bool Capture>
inline int32_t coupled_update(Accumulator<LAYER1_SIZE>* a, int output_bucket, Color color) {
    using namespace SIMD;
    const auto& [d, s, v] = a->delta;
    const int16_t* head = nnue_parameters.output_weights.data() + output_bucket*2*LAYER1_SIZE;
    // Each view contributes at most 256 terms per lane. Widen before
    // combining views, keeping the multiply loops in their native widths.
    auto sum = vdupq_n_s32(0);
    auto wide = vdupq_n_s64(0);
#if defined(__clang__) && defined(ALTAIR_QUAD_WIDTH) && ALTAIR_QUAD_WIDTH == 64
    #pragma clang loop unroll(full)
#endif
    for (size_t view = 0; view < FILE_VIEWS; ++view) {
        const size_t off = view * FEATURE_WIDTH;
        const auto x = coupled_side<Capture>(a->white.data()+off, a[-1].white.data()+off,
                    feature_row(d.first,view), feature_row(s.first,view),
                    Capture ? feature_row(v.first,view) : nullptr,
                    head + color*LAYER1_SIZE + off);
        const auto y = coupled_side<Capture>(a->black.data()+off, a[-1].black.data()+off,
                    feature_row(d.second,view), feature_row(s.second,view),
                    Capture ? feature_row(v.second,view) : nullptr,
                    head + (~color)*LAYER1_SIZE + off);
        if constexpr (FILE_VIEWS == 2)
            wide = vpadalq_s32(wide, vaddq_s32(x,y));
        else
            sum = vaddq_s32(sum, vaddq_s32(x,y));
    }
    a->pending = 0;
    if constexpr (FILE_VIEWS == 2) return vaddvq_s64(wide)/QA;
    return vaddvq_s32(sum)/QA;
}
}
#endif

namespace {
inline Score scale_output(int32_t dot_over_qa, int16_t bias) {
    if constexpr (FILE_VIEWS == 2)
        return static_cast<Score>((static_cast<int64_t>(dot_over_qa) + bias) * SCALE / QAB);
    return (dot_over_qa + bias) * SCALE / QAB;
}
} // namespace

Score NNUE_State::evaluate(const Position& position, Color color) const {

    const int output_bucket = MATERIAL_OUTPUT_BUCKETS == 1 ? 0 :
        (popcount(position.all_pieces) - 2) / MATERIAL_OUTPUT_BUCKET_DIVISOR;
#ifdef __ARM_NEON
    auto a = current_accumulator;
    if (a->pending && !a[-1].pending) {
        const auto out = a->pending == 1
          ? coupled_update<false>(a,output_bucket,color)
          : coupled_update<true>(a,output_bucket,color);
        return scale_output(out, nnue_parameters.output_bias[output_bucket]);
    }
#endif
    materialize();


    constexpr auto flatten = []() {
        if constexpr (SIMD::ARCH == SIMD::Arch::AUTO ||
                      LAYER1_SIZE % std::max<size_t>(1, SIMD::REGISTER_SIZE) != 0)
            return screlu_flatten;
        return screlu_flatten_simd;
    }();

    const auto output = color == WHITE
                        ? flatten(current_accumulator->white, current_accumulator->black, nnue_parameters.output_weights, output_bucket)
                        : flatten(current_accumulator->black, current_accumulator->white, nnue_parameters.output_weights, output_bucket);

    return scale_output(output, nnue_parameters.output_bias[output_bucket]);
}

#endif // evaluator format

std::pair<size_t, size_t> NNUE_State::get_feature_indices(Piece piece, Square sq) {
    constexpr size_t color_offset = 384;
    constexpr size_t piece_offset = 64;

    const Color color = get_color(piece);
    const auto piece_type = get_piece_type(piece);

    const auto white_idx = INPUT_SIZE * (current_accumulator->king_buckets[WHITE])
            +  color * color_offset + piece_type * piece_offset + static_cast<size_t>(sq);
    const auto black_idx = INPUT_SIZE * (current_accumulator->king_buckets[BLACK])
            + ~color * color_offset + piece_type * piece_offset + static_cast<size_t>(sq ^ 56);

    return {white_idx, black_idx};
}

#if !defined(ALTAIR_QUAD_FP32) && !defined(ALTAIR_QUAD_Q16)
int32_t NNUE_State::screlu_flatten(const std::array<int16_t, LAYER1_SIZE> &our,
                                   const std::array<int16_t, LAYER1_SIZE> &opp,
                                   const std::array<int16_t, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> &weights,
                                   int output_bucket) {
    HeadSum sum = 0;

    const int offset_1 = output_bucket * 2 * LAYER1_SIZE;
    const int offset_2 = offset_1 + LAYER1_SIZE;

    for (size_t i = 0; i < LAYER1_SIZE; i++) {
        sum += screlu(our[i]) * weights[offset_1 + i];
        sum += screlu(opp[i]) * weights[offset_2 + i];
    }

    return sum / QA;
}

int32_t NNUE_State::screlu_flatten_simd(const std::array<int16_t, LAYER1_SIZE> &our,
                                        const std::array<int16_t, LAYER1_SIZE> &opp,
                                        const std::array<int16_t, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> &weights,
                                        int output_bucket) {

#ifdef __ARM_FEATURE_MATMUL_INT8
    if (&weights==&nnue_parameters.output_weights && compact.valid) {
        const auto* w = compact.data.data() + output_bucket * 2 * LAYER1_SIZE;
        const auto x = flatten8(our.data(), w);
        const auto y = flatten8(opp.data(), w+LAYER1_SIZE);
        if constexpr (FILE_VIEWS == 2) return (x+y)/QA;
        return static_cast<int32_t>(uint32_t(x)+uint32_t(y))/QA;
    }
#endif

#ifdef __ARM_NEON
    // Fuse the widening multiply into four independent accumulation chains.
    using namespace SIMD;
    const int16_t* w = weights.data() + output_bucket * 2 * LAYER1_SIZE;
    int32x4_t a = vdupq_n_s32(0), b = a, c = a, d = a;
    const auto zero = vdupq_n_s16(0);
    const auto cap = vdupq_n_s16(QA);
    static_assert(LAYER1_SIZE % 8 == 0);
    #pragma clang loop unroll_count(4)
    for (size_t i = 0; i < LAYER1_SIZE; i += 8) {
        const auto x = vminq_s16(vmaxq_s16(vld1q_s16(our.data()+i), zero), cap);
        const auto y = vminq_s16(vmaxq_s16(vld1q_s16(opp.data()+i), zero), cap);
        const auto xw = vmulq_s16(x, vld1q_s16(w+i));
        const auto yw = vmulq_s16(y, vld1q_s16(w+LAYER1_SIZE+i));
        a = vmlal_s16(a, vget_low_s16(x), vget_low_s16(xw));
        b = vmlal_high_s16(b, x, xw);
        c = vmlal_s16(c, vget_low_s16(y), vget_low_s16(yw));
        d = vmlal_high_s16(d, y, yw);
    }
    if constexpr (FILE_VIEWS == 2)
        return (vaddlvq_s32(vaddq_s32(a,b)) + vaddlvq_s32(vaddq_s32(c,d))) / QA;
    return vaddvq_s32(vaddq_s32(vaddq_s32(a,b),vaddq_s32(c,d))) / QA;
#else
    auto sum = SIMD::vec_int32_zero();
    const int offset_1 = output_bucket * 2 * LAYER1_SIZE;
    const int offset_2 = offset_1 + LAYER1_SIZE;

    for (size_t i = 0; i < LAYER1_SIZE; i += SIMD::REGISTER_SIZE) {

        // OUR perspective
        auto our_weight = SIMD::int16_load(&our[i]);
        our_weight      = SIMD::vec_int16_clamp(our_weight, CRELU_MIN_VEC, QA_VEC);

        auto out_weight_1 = SIMD::int16_load(&weights[offset_1 + i]);
        auto our_product  = SIMD::vec_int16_madd_int32(our_weight, SIMD::vec_int16_multiply(our_weight, out_weight_1));

        sum = SIMD::vec_int32_add(sum, our_product);

        // OPP perspective
        auto opp_weight = SIMD::int16_load(&opp[i]);
        opp_weight      = SIMD::vec_int16_clamp(opp_weight, CRELU_MIN_VEC, QA_VEC);

        auto out_weight_2 = SIMD::int16_load(&weights[offset_2 + i]);
        auto opp_product  = SIMD::vec_int16_madd_int32(opp_weight, SIMD::vec_int16_multiply(opp_weight, out_weight_2));

        sum = SIMD::vec_int32_add(sum, opp_product);

    }

    if constexpr (FILE_VIEWS == 2) {
        // AVX2 has 8 lanes and AVX512 has 16. Sign extend each lane
        // before summing, and truncate only once after the full dot.
        std::array<int32_t, sizeof(sum) / sizeof(int32_t)> lanes;
        std::memcpy(lanes.data(), &sum, sizeof(sum));
        int64_t total = 0;
        for (auto lane : lanes) total += lane;
        return total / QA;
    }
    return SIMD::vec_int32_hadd(sum) / QA;
#endif
}

#endif // int16 evaluator

void NNUE_State::reset_nnue(const Position& position) {
    accumulator_stack.clear();
    for (auto& side:refresh) for(auto& r:side) { r.ready=false; std::fill_n(r.old,12,0); }
    current_accumulator = &accumulator_stack.emplace_back();

    current_accumulator->init();

    current_accumulator->king_buckets[WHITE] = KING_BUCKET_MAP[position.get_king_pos(WHITE)];
    current_accumulator->king_buckets[BLACK] = KING_BUCKET_MAP[position.get_king_pos(BLACK) ^ 56];

    // std::cout << current_accumulator->king_buckets[WHITE] << std::endl;
    // std::cout << current_accumulator->king_buckets[BLACK] << std::endl;

    for (int square = 0; square < 64; square++) {
        if (position.board[square] < EMPTY) {
            update_feature<true>(position.board[square], static_cast<Square>(square));
        }
    }
}
