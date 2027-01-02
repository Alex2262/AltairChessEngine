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

#ifdef __ARM_FEATURE_MATMUL_INT8
namespace {

#if defined(ALTAIR_QUAD_WIDTH) && ALTAIR_QUAD_WIDTH == 512
inline constexpr size_t signed_group = 16;

bool signed_channel_order(const NNUE_Params& params, std::array<size_t, FEATURE_WIDTH>& order) {
    // Runtime head order is [us, mirrored us, them, mirrored them].
    // In the common group the mover heads are stored negated.
    std::array<bool, FEATURE_WIDTH> selected{}, extreme{};
    size_t count = 0;
    for (size_t channel = 0; channel < FEATURE_WIDTH; ++channel) {
        bool need_exception = false;
        bool need_common = false;
        for (size_t head = 0; head < 4; ++head) {
            const int value = params.output_weights[head * FEATURE_WIDTH + channel];
            if (value < -128 || value > 128) return false;
            const int common_code = head < 2 ? -value : value;
            need_exception |= common_code == 128;
            need_common |= common_code == -128;
        }
        if (need_exception) {
            if (need_common || count == signed_group) return false;
            order[count++] = channel;
            selected[channel] = true;
        }
        extreme[channel] = need_exception || need_common;
    }

    for (size_t channel = 0; channel < FEATURE_WIDTH && count < signed_group; ++channel) {
        if (!extreme[channel]) {
            order[count++] = channel;
            selected[channel] = true;
        }
    }
    if (count != signed_group) return false;
    for (size_t channel = 0; channel < FEATURE_WIDTH; ++channel)
        if (!selected[channel]) order[count++] = channel;
    return true;
}

void permute_channels(NNUE_Params& params, const std::array<size_t, FEATURE_WIDTH>& order) {
    const auto permute_row = [&](int16_t* row) {
        std::array<int16_t, FEATURE_WIDTH> reordered;
        for (size_t i = 0; i < FEATURE_WIDTH; ++i) reordered[i] = row[order[i]];
        std::copy(reordered.begin(), reordered.end(), row);
    };
    for (size_t offset = 0; offset < params.feature_weights.size(); offset += FEATURE_WIDTH)
        permute_row(params.feature_weights.data() + offset);
    permute_row(params.feature_bias.data());
    for (size_t offset = 0; offset < params.output_weights.size(); offset += FEATURE_WIDTH)
        permute_row(params.output_weights.data() + offset);
}
#endif

struct alignas(64) Head8 {
    bool valid = false;
#if defined(ALTAIR_QUAD_WIDTH) && ALTAIR_QUAD_WIDTH == 512
    bool signed_groups = false;
#endif
    alignas(64) std::array<int8_t, LAYER1_SIZE * 2 * MATERIAL_OUTPUT_BUCKETS> data{};

    void load(NNUE_Params& params) {
        if constexpr (QA != 255 || CRELU_MIN != 0 || LAYER1_SIZE % 16 != 0) return;
        const auto& weights = params.output_weights;
        const auto byte_fits = [](int value) { return -128 <= value && value <= 127; };
        if (std::all_of(weights.begin(), weights.end(), byte_fits)) {
            std::copy(weights.begin(), weights.end(), data.begin());
            valid = true;
            return;
        }
#if defined(ALTAIR_QUAD_WIDTH) && ALTAIR_QUAD_WIDTH == 512
        std::array<size_t, FEATURE_WIDTH> order;
        if (!signed_channel_order(params, order)) return;
        permute_channels(params, order);
        for (size_t i = 0; i < data.size(); ++i) {
            const bool mover = i < LAYER1_SIZE;
            const bool exceptional = i % FEATURE_WIDTH < signed_group;
            const int value = weights[i];
            data[i] = static_cast<int8_t>(mover == exceptional ? value : -value);
        }
        signed_groups = valid = true;
#endif
    }
};

// The parameter initializer fills this table before any evaluation. Constant
// initialization also makes it safe when word-parameter loading is dynamic.
constinit Head8 compact{};
} // namespace
#endif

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
#ifdef __ARM_FEATURE_MATMUL_INT8
    compact.load(p);
#endif
    return p;
}();

#ifdef __ARM_FEATURE_MATMUL_INT8
namespace {
#if defined(ALTAIR_QUAD_WIDTH) && ALTAIR_QUAD_WIDTH == 512
using namespace SIMD;

struct Dot {
    int32x4_t lo = vdupq_n_s32(0);
    int32x4_t hi = vdupq_n_s32(0);

    void add(int16x8_t x, int16x8_t y, const int8_t* weights) {
        const auto u = vqmovun_high_s16(vqmovun_s16(x), y);
        const auto p = vreinterpretq_u8_u16(vmull_u8(vget_low_u8(u), vget_low_u8(u)));
        const auto q = vreinterpretq_u8_u16(vmull_high_u8(u, u));
        const auto w = vld1q_s8(weights);
        lo = vusdotq_s32(lo, vuzp1q_u8(p, q), w);
        hi = vusdotq_s32(hi, vuzp2q_u8(p, q), w);
    }

    int32x4_t lanes() const {
        return vaddq_s32(lo, vshlq_n_s32(hi, 8));
    }
};

template <class Load>
inline int32x4_t signed_dot(const int8_t* weights, bool mover, Load load) {
    Dot exception;
    const auto [x, y] = load(0);
    exception.add(x, y, weights);

    Dot common;
    #pragma clang loop unroll_count(2)
    for (size_t i = signed_group; i < FEATURE_WIDTH; i += 16) {
        const auto [low, high] = load(i);
        common.add(low, high, weights + i);
    }

    // Mover heads store the common block negated. Opponent heads store
    // the exceptional block negated. Individual weights can have either sign.
    // A lane covers at most 128 terms, so subtraction fits signed int32.
    return mover ? vsubq_s32(exception.lanes(), common.lanes())
                 : vsubq_s32(common.lanes(), exception.lanes());
}

template <bool Mover>
inline int64_t flatten_signed(const int16_t* features, const int8_t* weights) {
    return vaddlvq_s32(signed_dot(weights, Mover, [&](size_t i) {
        return std::pair{vld1q_s16(features + i), vld1q_s16(features + i + 8)};
    }));
}

template <bool Capture>
inline int32x4_t update_signed(int16_t* __restrict dst, const int16_t* parent,
                        const int16_t* add, const int16_t* sub, const int16_t* victim,
                        const int8_t* weights, bool mover) {
    return signed_dot(weights, mover, [&](size_t i) {
        auto x = vsubq_s16(vaddq_s16(vld1q_s16(parent+i), vld1q_s16(add+i)), vld1q_s16(sub+i));
        auto y = vsubq_s16(vaddq_s16(vld1q_s16(parent+i+8), vld1q_s16(add+i+8)), vld1q_s16(sub+i+8));
        if constexpr (Capture) {
            x = vsubq_s16(x, vld1q_s16(victim+i));
            y = vsubq_s16(y, vld1q_s16(victim+i+8));
        }
        vst1q_s16(dst+i, x);
        vst1q_s16(dst+i+8, y);
        return std::pair{x, y};
    });
}

#endif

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



#ifdef __ARM_NEON
namespace {
template <bool Capture>
inline auto coupled_side(int16_t* __restrict dst, const int16_t* parent,
                             const int16_t* add, const int16_t* sub, const int16_t* victim,
                             const int16_t* weight) {

#ifdef __ARM_FEATURE_MATMUL_INT8
    if (compact.valid) {
        using namespace SIMD;
        const size_t offset = weight - nnue_parameters.output_weights.data();
        const auto* w = compact.data.data() + offset;
#if defined(ALTAIR_QUAD_WIDTH) && ALTAIR_QUAD_WIDTH == 512
        if (compact.signed_groups)
            return update_signed<Capture>(dst, parent, add, sub, victim, w, offset < LAYER1_SIZE);
#endif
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
#if defined(ALTAIR_QUAD_WIDTH) && ALTAIR_QUAD_WIDTH == 512
        if (compact.signed_groups) {
            HeadSum sum = 0;
            for (size_t i = 0; i < LAYER1_SIZE; i += FEATURE_WIDTH) {
                sum += flatten_signed<true>(our.data() + i, w + i);
                sum += flatten_signed<false>(opp.data() + i, w + LAYER1_SIZE + i);
            }
            return sum / QA;
        }
#endif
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
