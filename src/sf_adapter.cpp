// Link the SF19 evaluator adapter with the pinned GPLv3 Stockfish source.
#ifdef SF_STUDY
#include "sf_adapter.h"

// Altair's simd.h includes the native header inside its own namespace.
// Include it at global scope first so Stockfish can also use the intrinsics.
#if defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__i386__) || defined(__x86_64__)
#include <immintrin.h>
#endif

#include "position.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <memory>
#include <stdexcept>

#include <attacks.h>
#include <evaluate.h>
#include <nnue/network.h>
#include <nnue/nnue_accumulator.h>
#include <position.h>

namespace Stockfish {
// Reconstruct a standard chess position in memory, using SF's own state and
// threat initialization. No FEN parsing, UCI calls or per-node heap allocation.
// The sole SF Position header change grants this struct friend access.
struct AltairImport {
    static void set(Position& p, StateInfo& st, const ::Position& alt, int halfmoves) {
        p.st = &st;
        p.sideToMove = alt.side == ::WHITE ? WHITE : BLACK;
        st.rule50 = halfmoves;
        st.epSquare = Square(alt.ep_square);
        for (auto b = alt.all_pieces; b; b &= b - 1) {
            const auto sq = std::countr_zero(b);
            const auto ap = alt.board[sq];
            p.put_piece(make_piece(ap < ::BLACK_PAWN ? WHITE : BLACK,
                                   PieceType(1 + unsigned(ap) % 6)), Square(sq));
        }
        if (alt.castle_ability_bits & 1) p.set_castling_right(WHITE, SQ_H1);
        if (alt.castle_ability_bits & 2) p.set_castling_right(WHITE, SQ_A1);
        if (alt.castle_ability_bits & 4) p.set_castling_right(BLACK, SQ_H8);
        if (alt.castle_ability_bits & 8) p.set_castling_right(BLACK, SQ_A8);
        // SF keeps en passant only if at least one legal capture exists.
        if (st.epSquare != SQ_NONE) {
            const auto us = p.sideToMove;
            const auto ep = st.epSquare;
            Bitboard candidates = Attacks::attacks_bb<PAWN>(ep, ~us) & p.pieces(us, PAWN);
            const Bitboard target = p.pieces(~us, PAWN) & (ep + pawn_push(~us));
            st.epSquare = SQ_NONE;
            while (candidates && target) {
                const Bitboard occ = p.pieces() ^ target ^ ep ^ pop_lsb(candidates);
                if (!(p.attackers_to(p.square<KING>(us), occ) & p.pieces(~us) & ~target)) {
                    st.epSquare = ep;
                    break;
                }
            }
        }
        p.set_state();
    }
};

namespace {
namespace NN = Eval::NNUE;
#ifdef SF_OB
static_assert(NN::EvalFile::defaultName == "nn-1a298aa575a0.nnue");
#endif

struct Evaluator {
    NN::Network net{};
    NN::AccumulatorStack stack;
    std::unique_ptr<NN::AccumulatorCaches> cache;
    Evaluator() {
        Attacks::init();
        Position::init();
        NN::EvalFile file;
        net.load_internal(file);
        if (!file.current) throw std::runtime_error("SF19 embedded net unavailable");
        cache = std::make_unique<NN::AccumulatorCaches>(net);
    }

    SFResult run(const ::Position& alt, int clock, bool checked) {
        Position p{};
        StateInfo st{};
        AltairImport::set(p, st, alt, clock);
        if (bool(p.checkers()) != checked)
            throw std::logic_error("SF and Altair check flags disagree");
        stack.reset(); // No move deltas. Retain SF's per-king refresh cache.
        const auto [psqt, positional] = net.evaluate(p, stack, *cache);
        const int raw = psqt + positional;
        // SF19 evaluate.cpp at optimism = 0. Repeated here so that both raw
        // outputs are observable and we never call Eval::evaluate in check.
        // On checked Altair qsearch nodes this arithmetic is an extension.
        const int adjusted = raw - raw * i64(std::abs(psqt - positional)) / 18236;
        const int material = 534 * p.count<PAWN>() + p.non_pawn_material();
        int v = adjusted + adjusted * i64(material) / 91000;
        v -= v * clock / 199;
        v = std::clamp(v, VALUE_TB_LOSS_IN_MAX_PLY + 1, VALUE_TB_WIN_IN_MAX_PLY - 1);
        return {psqt, positional, raw, v};
    }
};
}
}

static Stockfish::Evaluator& study_evaluator() {
    // Single search thread, persistent across UCI search worker lifetimes.
    static auto evaluator = std::make_unique<Stockfish::Evaluator>();
    return *evaluator;
}

void sf_preload() { (void)study_evaluator(); }

SFResult sf_evaluate(const Position& p, int halfmoves, bool checked) {
    if (p.fischer_random_chess) throw std::invalid_argument("SF study requires standard chess");
    return study_evaluator().run(p, halfmoves, checked);
}
#endif
