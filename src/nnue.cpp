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

#ifndef ALTAIR_EVALFILE
#define ALTAIR_EVALFILE ALTAIR_SRC_DIR "ceres-net.bin"
#endif
INCBIN(nnue, ALTAIR_EVALFILE);

// Raw files can omit the trailing alignment padding. Read only the payload.
NNUE_Params::NNUE_Params() {
    constexpr size_t bytes = offsetof(NNUE_Params, output_bias) + sizeof(output_bias);
#ifdef ALTAIR_THREAT512
    if (gnnueSize != bytes + sizeof(threat_weights)) std::abort();
    std::memcpy(threat_weights.data(), gnnueData + bytes, sizeof(threat_weights));
#else
    if (gnnueSize != bytes && gnnueSize != sizeof(NNUE_Params)) std::abort();
#endif
    std::memcpy(this, gnnueData, bytes);
    if constexpr (MATERIAL_OUTPUT_BUCKETS > 1) {
        const auto heads = output_weights;
        for (size_t i = 0; i < 2 * LAYER1_SIZE; ++i)
            for (size_t j = 0; j < MATERIAL_OUTPUT_BUCKETS; ++j)
                output_weights[j * 2 * LAYER1_SIZE + i] = heads[i * MATERIAL_OUTPUT_BUCKETS + j];
    }
}

const NNUE_Params nnue_parameters;

#ifdef __ARM_FEATURE_MATMUL_INT8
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

template <unsigned Unroll, typename Load>
inline int32_t flatten8(Load load, const int8_t* w) {
    using namespace SIMD;
    int32x4_t lo = vdupq_n_s32(0), hi = lo;
    #pragma clang loop unroll_count(Unroll)
    for (size_t i=0; i<LAYER1_SIZE; i+=16) {
        auto x = load(i);
        auto y = load(i+8);
        auto u = vqmovun_high_s16(vqmovun_s16(x), y);
        auto p = vreinterpretq_u8_u16(vmull_u8(vget_low_u8(u), vget_low_u8(u)));
        auto q = vreinterpretq_u8_u16(vmull_high_u8(u,u));
        const auto weight = vld1q_s8(w+i);
        lo = vusdotq_s32(lo, vuzp1q_u8(p,q), weight);
        hi = vusdotq_s32(hi, vuzp2q_u8(p,q), weight);
    }
    return vaddvq_s32(vaddq_s32(lo,vshlq_n_s32(hi,8)));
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
        row.values = nnue_parameters.feature_bias;
        row.ready = true;
    }
    for (int p=0; p<12; ++p) {
        auto needed = position.pieces[p], prior = row.old[p];
        if (prior == needed) continue;
        row.old[p] = needed;
        auto add = needed & ~prior, rem = prior & ~needed;
        const auto index = [&](Square sq) {
            auto [w, b] = get_feature_indices(Piece(p),sq);
            return (color == WHITE ? w : b) * LAYER1_SIZE;
        };
        while (add) activate_all(row.values,index(poplsb(add)));
        while (rem) deactivate_all(row.values,index(poplsb(rem)));
    }
    auto& dst=color==WHITE?current_accumulator->white:current_accumulator->black;
    dst=row.values;

}



#ifdef __ARM_NEON
namespace {
template <typename Load>
inline int32_t flatten_side(Load load, const int16_t* weight) {
#ifdef __ARM_FEATURE_MATMUL_INT8
    if (compact.valid)
        return flatten8<2>(load, compact.data.data() + (weight - nnue_parameters.output_weights.data()));
#endif
    using namespace SIMD;
    int32x4_t a = vdupq_n_s32(0), b = a, c = a, d = a;
    const auto zero = vdupq_n_s16(0);
    const auto cap = vdupq_n_s16(QA);
    static_assert(LAYER1_SIZE % 16 == 0);
    #pragma clang loop unroll_count(2)
    for (size_t i=0; i<LAYER1_SIZE; i+=16) {
        const auto x = vminq_s16(vmaxq_s16(load(i),zero),cap);
        const auto y = vminq_s16(vmaxq_s16(load(i+8),zero),cap);
        const auto xw = vmulq_s16(x, vld1q_s16(weight+i));
        const auto yw = vmulq_s16(y, vld1q_s16(weight+i+8));
        a = vmlal_s16(a,vget_low_s16(x),vget_low_s16(xw));
        b = vmlal_high_s16(b,x,xw);
        c = vmlal_s16(c,vget_low_s16(y),vget_low_s16(yw));
        d = vmlal_high_s16(d,y,yw);
    }
    return vaddvq_s32(vaddq_s32(vaddq_s32(a,b),vaddq_s32(c,d)));
}

template <size_t N>
using ThreatRows = std::array<const int16_t*, N>;

template <size_t N>
inline SIMD::int16x8_t add_threats(SIMD::int16x8_t value, size_t i, const ThreatRows<N>& threats) {
    using namespace SIMD;
    for (const auto* row : threats) value = vaddq_s16(value, vld1q_s16(row + i));
    return value;
}

template <bool Capture, size_t N>
inline int32_t coupled_side(int16_t* __restrict dst, const int16_t* parent,
                            const int16_t* add, const int16_t* sub, const int16_t* victim,
                            const int16_t* weight, const ThreatRows<N>& threats) {
    using namespace SIMD;
    const auto load = [&](size_t i) {
        auto value = vsubq_s16(vaddq_s16(vld1q_s16(parent+i), vld1q_s16(add+i)), vld1q_s16(sub+i));
        if constexpr (Capture) value = vsubq_s16(value, vld1q_s16(victim+i));
        vst1q_s16(dst+i, value);
        return add_threats(value, i, threats);
    };
    return flatten_side(load, weight);
}

int32_t combine_sides(int32_t mover, int32_t opponent) {
    return static_cast<int32_t>(uint32_t(mover) + uint32_t(opponent)) / QA;
}

template <bool Capture, size_t N = 0>
inline int32_t coupled_update(Accumulator<LAYER1_SIZE>* a, int output_bucket, Color color,
                              const ThreatRows<N>& threats = {}) {
    const auto w = nnue_parameters.feature_weights.data();
    const auto& [d, s, v] = a->delta;
    const int16_t* head = nnue_parameters.output_weights.data() + output_bucket*2*LAYER1_SIZE;
    const auto evaluate_side = [&](Color side, const int16_t* weights, const auto& rows) {
        const auto index = [side](const auto& pair) { return side == WHITE ? pair.first : pair.second; };
        auto& dst = side == WHITE ? a->white : a->black;
        const auto& parent = side == WHITE ? a[-1].white : a[-1].black;
        return coupled_side<Capture>(dst.data(), parent.data(), w + index(d)*LAYER1_SIZE,
                                     w + index(s)*LAYER1_SIZE, Capture ? w + index(v)*LAYER1_SIZE : nullptr,
                                     weights, rows);
    };
    const auto mover = evaluate_side(color, head, threats);
    const auto opponent = evaluate_side(~color, head + LAYER1_SIZE, ThreatRows<0>{});
    a->pending = 0;
    return combine_sides(mover, opponent);
}
}
#endif

namespace {
constexpr auto flatten = []() {
    if constexpr (SIMD::ARCH == SIMD::Arch::AUTO ||
                  LAYER1_SIZE % std::max<size_t>(1, SIMD::REGISTER_SIZE) != 0)
        return NNUE_State::screlu_flatten;
    return NNUE_State::screlu_flatten_simd;
}();

#ifdef ALTAIR_THREAT512
#ifdef __ARM_NEON
template <size_t N>
int32_t flatten_few_threats(const NNUE_State& state, Color color, int output_bucket,
                            const ThreatRows<N>& threats) {
    using namespace SIMD;
    auto* a = state.current_accumulator;
    if (a->pending && !a[-1].pending) {
        return a->pending == 1 ? coupled_update<false>(a, output_bucket, color, threats)
                               : coupled_update<true>(a, output_bucket, color, threats);
    }
    state.materialize();
    const auto* base = color == WHITE ? a->white.data() : a->black.data();
    const auto* opponent = color == WHITE ? a->black.data() : a->white.data();
    const auto* head = nnue_parameters.output_weights.data() + output_bucket * 2 * LAYER1_SIZE;
    const auto our_dot = flatten_side([&](size_t i) { return add_threats(vld1q_s16(base+i), i, threats); }, head);
    const auto opp_dot = flatten_side([&](size_t i) { return vld1q_s16(opponent+i); }, head + LAYER1_SIZE);
    return combine_sides(our_dot, opp_dot);
}
#endif

int32_t flatten_threats(const NNUE_State& state, const Position& position, Color color,
                        Bitboard victims, int output_bucket) {
    const auto& accumulator = *state.current_accumulator;
    const unsigned orientation = (color == BLACK ? 56 : 0)
                                 ^ (accumulator.king_buckets[color] >= 8 ? 7 : 0);
    const auto next_row = [&]() {
        const Square square = poplsb(victims);
        const auto type = get_piece_type(position.board[square]);
        const auto row = type * N_SQUARES + (square ^ orientation);
        return nnue_parameters.threat_weights.data() + row * LAYER1_SIZE;
    };
    const auto* first = next_row();
#ifdef __ARM_NEON
    if (!victims) return flatten_few_threats(state, color, output_bucket, ThreatRows<1>{first});
    const auto* second = next_row();
    if (!victims) return flatten_few_threats(state, color, output_bucket, ThreatRows<2>{first, second});
#endif

    state.materialize();
    const auto& base = color == WHITE ? accumulator.white : accumulator.black;
    const auto& opponent = color == WHITE ? accumulator.black : accumulator.white;
    const auto& weights = nnue_parameters.output_weights;

    // The integer bound assumes a legal side has at most 15 non-king pieces.
#ifdef __ARM_NEON
    constexpr int rows_already_selected = 2;
#else
    constexpr int rows_already_selected = 1;
#endif
    if (popcount(victims) + rows_already_selected > 15) return flatten(base, opponent, weights, output_bucket);

    alignas(64) std::array<int16_t, LAYER1_SIZE> mover;
#ifdef __ARM_NEON
    for (size_t i = 0; i < LAYER1_SIZE; ++i) mover[i] = base[i] + first[i] + second[i];
#else
    for (size_t i = 0; i < LAYER1_SIZE; ++i) mover[i] = base[i] + first[i];
#endif
    while (victims) {
        const auto* row = next_row();
        for (size_t i = 0; i < LAYER1_SIZE; ++i) mover[i] += row[i];
    }
    return flatten(mover, opponent, weights, output_bucket);
}
#endif
} // namespace

Score NNUE_State::evaluate(const Position& position, Color color) const {

    const int output_bucket = (popcount(position.all_pieces) - 2) / MATERIAL_OUTPUT_BUCKET_DIVISOR;
#ifdef ALTAIR_THREAT512
    const Bitboard victims = position.threats & position.our_pieces & ~position.get_pieces(KING, position.side);
    if (victims) {
        const auto out = flatten_threats(*this, position, color, victims, output_bucket);
        return (out + nnue_parameters.output_bias[output_bucket]) * SCALE / QAB;
    }
#endif
#ifdef __ARM_NEON
    auto a = current_accumulator;
    if (a->pending && !a[-1].pending) {
        const auto out = a->pending == 1
          ? coupled_update<false>(a,output_bucket,color)
          : coupled_update<true>(a,output_bucket,color);
        return (out + nnue_parameters.output_bias[output_bucket]) * SCALE / QAB;
    }
#endif
    materialize();

    const auto output = color == WHITE
                        ? flatten(current_accumulator->white, current_accumulator->black, nnue_parameters.output_weights, output_bucket)
                        : flatten(current_accumulator->black, current_accumulator->white, nnue_parameters.output_weights, output_bucket);

    return (output + nnue_parameters.output_bias[output_bucket]) * SCALE / QAB;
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
    int32_t sum = 0;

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
        using namespace SIMD;
        const auto* w = compact.data.data() + output_bucket * 2 * LAYER1_SIZE;
        const int32_t x = flatten8<4>([&](size_t i) { return vld1q_s16(our.data()+i); }, w);
        const int32_t y = flatten8<4>([&](size_t i) { return vld1q_s16(opp.data()+i); }, w+LAYER1_SIZE);
        return combine_sides(x, y);
    }
#endif

#ifdef __ARM_NEON
    // Exact mod-2^16 products and mod-2^32 reduction, matching the source.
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

    return SIMD::vec_int32_hadd(sum) / QA;
#endif
}

void NNUE_State::reset_nnue(const Position& position) {
    accumulator_stack.clear();
    for (auto& side:refresh) for(auto& r:side) { r.ready=false; std::fill_n(r.old,12,0); }
    current_accumulator = &accumulator_stack.emplace_back();

    current_accumulator->init(nnue_parameters.feature_bias);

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
