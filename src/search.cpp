

#include <thread>
#include <iostream>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <cassert>
#include "search.h"
#include "evaluation_classic.h"
#include "move.h"
#include "useful.h"
#include "see.h"
#include "wdl.h"
#include "search_parameters.h"
#ifdef SF_STUDY
#include "sf_adapter.h"
#endif


// Initialize a table for Late Move Reductions, and the base reductions to be applied
void Engine::initialize_lmr_reductions() {
    // The zero row and column stay zero. log(0) is undefined for this table.
    for (Ply depth = 1; depth < MAX_AB_DEPTH; depth++) {
        for (int moves = 1; moves < 64; moves++) {
            LMR_REDUCTIONS_QUIET[depth][moves] =
                    static_cast<int>(std::max(0.0,
                                     std::log(depth) * std::log(moves) / double(search_params.LMR_divisor_quiet.v / 100.0)
                                     + double(search_params.LMR_base_quiet.v / 100.0)));
        }
    }
}


void Engine::resize_tt(uint64_t mb) {
    const size_t entries = static_cast<size_t>(mb) * 1048576 / 24;

    const uint64_t exponent = std::floor(std::log2(entries));
    const size_t new_entries = std::pow(2, exponent);

    transposition_table.resize(new_entries);
}


// Clear the transposition table
void Engine::clear_tt() {
    static_assert(sizeof(TT_Entry)==24);
    // A single search owner can invalidate the old table in constant time.
    // Shared searches start with a fully cleared table and no lazy resets.
    if (++generation == 0 || num_threads > 1) {
        generation = 0;
        for (TT_Entry& slot : transposition_table) slot = {};
    }
}


// Resets the Engine object for a new search
void Engine::reset() {
    stopped = true;
#ifdef SF_STUDY
    study_calls = study_checks = 0;
    search_results.score = SCORE_NONE;
#endif
    std::memset(node_table, 0, sizeof(node_table));

    for (Thread_State& thread_state : thread_states) {
        thread_state.current_search_depth = 1;
        thread_state.search_ply = 0;
        thread_state.selective_depth = 0;

        thread_state.node_count = 0;
        std::memset(thread_state.killer_moves, 0, sizeof(thread_state.killer_moves));
    }

    std::memset(pv_length, 0, sizeof(pv_length));
    if (!root_only()) std::memset(pv_table, 0, sizeof(pv_table));
    else pv_table[0][0] = NO_MOVE;

#ifdef SHOW_STATISTICS
    search_results.alpha_raised_count = 0;
    std::memset(search_results.qsearch_fail_highs, 0, sizeof(search_results.qsearch_fail_highs));
    std::memset(search_results.search_fail_highs, 0, sizeof(search_results.search_fail_highs));
    std::memset(search_results.search_fail_high_types, 0, sizeof(search_results.search_fail_high_types));
#endif

    root_moves.clear();
}


// Resets the Engine object for a new game
void Engine::new_game() {
    reset();

    for (Thread_State& thread_state : thread_states) {
        std::memset(thread_state.repetition_table, 0, sizeof(thread_state.repetition_table));
        std::memset(thread_state.killer_moves, 0, sizeof(thread_state.killer_moves));
        std::memset(thread_state.history_moves, 0, sizeof(thread_state.history_moves));
        std::memset(thread_state.capture_history, 0, sizeof(thread_state.capture_history));
        std::memset(thread_state.continuation_history, 0, sizeof(thread_state.continuation_history));
        std::memset(thread_state.correction_history, 0, sizeof(thread_state.correction_history));
        std::memset(thread_state.correction_history_np, 0, sizeof(thread_state.correction_history_np));
        std::memset(thread_state.correction_history_major, 0, sizeof(thread_state.correction_history_major));
        std::memset(thread_state.correction_history_minor, 0, sizeof(thread_state.correction_history_minor));

        thread_state.game_ply = 0;
        thread_state.fifty_move = 0;

    }

    stopped = true;

    std::memset(pv_length, 0, sizeof(pv_length));
    if (!root_only()) std::memset(pv_table, 0, sizeof(pv_table));
    else pv_table[0][0] = NO_MOVE;
    clear_tt();
}


// Search can cut a cycle on its second occurrence. A played game needs three.
bool Thread_State::detect_repetition(int occurrences) const {
    int count = 1;
    const int first = std::max(0, game_ply - fifty_move);
    for (int i = game_ply - 2; i >= first; i -= 2) {
        if (repetition_table[i] == repetition_table[game_ply] && ++count >= occurrences)
            return true;
    }

    return false;
}


Score& Thread_State::get_continuation_history_entry(InformativeMove last_move, InformativeMove informative_move) {
    return continuation_history[last_move.selected()]
                               [last_move.target()]
                               [position.board[informative_move.origin()]]
                               [informative_move.target()];
}


void Thread_State::update_correction_history_entry(Score& c_hist_entry, Ply depth, Score diff) {
    // A mate-sized residual can overflow int32 when weighted, before clamping.
    const int64_t scaled_diff = int64_t(diff) * correction_history_grain;
    const int new_weight = std::min((1 + depth) * (1 + depth), 144);
    const int64_t weighted = int64_t(c_hist_entry) * (correction_history_weight_scale - new_weight)
                             + scaled_diff * new_weight;
    c_hist_entry = static_cast<Score>(std::clamp<int64_t>(weighted / correction_history_weight_scale,
                                                          -correction_history_max, correction_history_max));
}


void Thread_State::update_correction_history_score(Ply depth, Score diff) {
    update_correction_history_entry(correction_history[position.side][position.pawn_hash_key % correction_history_size],
                                    depth, diff);

    update_correction_history_entry(correction_history_np[position.side][position.np_hash_key % correction_history_size],
                                    depth, diff);

    update_correction_history_entry(correction_history_major[position.side][position.major_hash_key % correction_history_size],
                                    depth, diff);

    update_correction_history_entry(correction_history_minor[position.side][position.minor_hash_key % correction_history_size],
                                    depth, diff);
}

Score Thread_State::get_correction_score(Score& c_hist_entry) {
    return c_hist_entry / correction_history_grain;
}

Score Thread_State::correct_evaluation(Score evaluation) {
    Score corrected = evaluation;

    corrected += get_correction_score(correction_history[position.side][position.pawn_hash_key % correction_history_size]);
    corrected += get_correction_score(correction_history_np[position.side][position.np_hash_key % correction_history_size]);
    corrected += get_correction_score(correction_history_major[position.side][position.major_hash_key % correction_history_size]);
    corrected += get_correction_score(correction_history_minor[position.side][position.minor_hash_key % correction_history_size]);

    return corrected;
}


// Probes the transposition table for a matching entry based on the position's hash key and other factors.
short Engine::probe_tt_entry(int thread_id, Hash hash_key, Score alpha, Score beta, Ply depth,
                             TT_Entry& return_entry) {
    const TT_Entry& tt_entry = visible_entry(transposition_table[hash_key & (transposition_table.size() - 1)]);

    if (tt_entry.key == hash_key) {
        return_entry.move = tt_entry.move;
        return_entry.depth = tt_entry.depth;
        return_entry.flag = tt_entry.flag;

        return_entry.score = tt_entry.score;
        // A matching key supplies the raw static score irrespective of the
        // search bound. On a miss the caller's local default is NO_EVALUATION.
        if (num_threads == 1 && use_nnue) return_entry.evaluation = tt_entry.evaluation;

        // Adjust mate scores based on ply
        if (return_entry.score < -MATE_BOUND) return_entry.score += thread_states[thread_id].search_ply;
        else if (return_entry.score > MATE_BOUND) return_entry.score -= thread_states[thread_id].search_ply;

        if (tt_entry.depth >= depth) {

            if (tt_entry.flag == HASH_FLAG_EXACT) return RETURN_HASH_SCORE;
            if (tt_entry.flag == HASH_FLAG_UPPER && return_entry.score <= alpha) return RETURN_HASH_SCORE;
            if (tt_entry.flag == HASH_FLAG_LOWER && return_entry.score >= beta) return RETURN_HASH_SCORE;
        }

        return USE_HASH_MOVE;
    }

    return NO_HASH_ENTRY;
}


// Records an entry to the transposition table
void Engine::record_tt_entry(int thread_id, Hash hash_key, Score score, short tt_flag, Move move, Ply depth,
                             Score static_eval, bool tt_pv) {

    TT_Entry& tt_entry = writable_entry(transposition_table[hash_key & (transposition_table.size() - 1)]);

    if      (score < -MATE_BOUND) score -= thread_states[thread_id].search_ply;
    else if (score >  MATE_BOUND) score += thread_states[thread_id].search_ply;

    Ply artificial_depth = depth + 3 + 2 * tt_pv;

    if (tt_entry.key != hash_key || artificial_depth >= tt_entry.depth || tt_flag == HASH_FLAG_EXACT) {
        tt_entry.key        = hash_key;
        tt_entry.depth      = depth;
        tt_entry.flag       = tt_flag;
        tt_entry.score      = score;
        tt_entry.evaluation = static_eval;
        tt_entry.pv_node    = tt_pv;

        if (tt_flag != HASH_FLAG_UPPER || tt_entry.key != hash_key || tt_entry.move == NO_MOVE) {
            tt_entry.move = move;
        }
    }
}


// Probes the transposition table for a matching entry (only for quiescence search)
short Engine::probe_tt_entry_q(int thread_id, Hash hash_key, Score alpha, Score beta,
                               TT_Entry& return_entry) {
    const TT_Entry& tt_entry = visible_entry(transposition_table[hash_key & (transposition_table.size() - 1)]);

    if (tt_entry.key == hash_key) {
        return_entry.move  = tt_entry.move;
        return_entry.depth = tt_entry.depth;
        return_entry.flag  = tt_entry.flag;
        return_entry.score = tt_entry.score;

        if      (return_entry.score < -MATE_BOUND) return_entry.score += thread_states[thread_id].search_ply;
        else if (return_entry.score >  MATE_BOUND) return_entry.score -= thread_states[thread_id].search_ply;

        if (tt_entry.flag == HASH_FLAG_EXACT) return RETURN_HASH_SCORE;
        if (tt_entry.flag == HASH_FLAG_UPPER && return_entry.score <= alpha) return RETURN_HASH_SCORE;
        if (tt_entry.flag == HASH_FLAG_LOWER && return_entry.score >= beta) return RETURN_HASH_SCORE;

        return USE_HASH_MOVE;
    }

    return NO_HASH_ENTRY;
}


// Records an entry to the transposition table (only for quiescence search)
void Engine::record_tt_entry_q(int thread_id, Hash hash_key, Score score, short tt_flag, Move move,
                               Score static_eval, bool tt_pv) {
    TT_Entry& tt_entry = writable_entry(transposition_table[hash_key & (transposition_table.size() - 1)]);

    if      (score < -MATE_BOUND) score -= thread_states[thread_id].search_ply;
    else if (score >  MATE_BOUND) score += thread_states[thread_id].search_ply;

    if (tt_entry.key != hash_key || tt_flag == HASH_FLAG_EXACT) {
        tt_entry.key        = hash_key;
        tt_entry.depth      = -1;
        tt_entry.flag       = tt_flag;
        tt_entry.score      = score;
        tt_entry.evaluation = static_eval;
        tt_entry.pv_node    = tt_pv;

        if (tt_flag != HASH_FLAG_UPPER || tt_entry.key != hash_key || tt_entry.move == NO_MOVE) {
            tt_entry.move = move;
        }
    }
}


// Probes the transposition table for an evaluation
Score Engine::probe_tt_evaluation(Hash hash_key) {
    const TT_Entry& tt_entry = visible_entry(transposition_table[hash_key & (transposition_table.size() - 1)]);
    if (tt_entry.key == hash_key && tt_entry.evaluation != NO_EVALUATION) return tt_entry.evaluation;
    return NO_EVALUATION;
}

// Prefetching for cache
void Engine::tt_prefetch_read(Hash hash_key) {
    __builtin_prefetch(&transposition_table[hash_key & (transposition_table.size() - 1)]);
}


bool Engine::check_time() {
    const auto time = std::chrono::high_resolution_clock::now();
    const uint64_t current_time = std::chrono::duration_cast<std::chrono::milliseconds>
            (std::chrono::time_point_cast<std::chrono::milliseconds>(time).time_since_epoch()).count();

    if (current_time - start_time >= hard_time_limit) {
        stopped = true;
        return true;
    }

    return false;
}

bool Engine::check_nodes() {

    uint64_t total_nodes = 0;
    for (Thread_State& thread_state_i : thread_states) {
        total_nodes += thread_state_i.node_count;
    }

    if (hard_node_limit && total_nodes >= hard_node_limit) {
        stopped = true;
        return true;
    }

    return false;
}


Score Engine::evaluate(int thread_id) {
    const Position& position = thread_states[thread_id].position;

#ifdef SF_STUDY
    // Count fresh static calls only. Altair's qsearch can stand pat in check,
    // outside the normal Stockfish wrapper contract. Track this separately.
    const bool checked = position.is_attacked(position.get_king_pos(position.side), position.side);
    ++study_calls;
    study_checks += checked;
    if (study_stockfish) {
        const auto result = sf_evaluate(position, thread_states[thread_id].fifty_move, checked);
        return result.score * study_scale / 1000;
    }
#endif
    if (use_nnue) return position.nnue_state.evaluate(position, position.side);
    return evaluate_classic(position);
}

static inline void update_search_nnue(Engine& engine, Position& position, State& state) {
#ifdef SF_STUDY
    // A fresh Stockfish evaluation never consumes Ceres' incremental stack.
    // make_move clears NNUE_pushed, so undo_move will skip the pop as well.
    if (engine.study_stockfish) return;
#else
    (void)engine;
#endif
    position.update_nnue(state, true);
}


// History entry updates with scaling
void update_history_entry(Score& score, Score bonus, Score max_score) {
    bonus *= 32;
    score += bonus - (score * abs(bonus)) / max_score;
}


void update_histories(Thread_State& thread_state, InformativeMove informative_move,
                      InformativeMove last_moves[], bool quiet, bool winning_capture,
                      int bonus) {

    const auto& searched_quiets = thread_state.searched_quiets[thread_state.search_ply];
    const auto& searched_noisy  = thread_state.searched_noisy [thread_state.search_ply];

    const Position& position = thread_state.position;
    const Move      move     = informative_move.normal_move();

    const bool threat_origin = (position.threats >> move.origin()) & 1;
    const bool threat_target = (position.threats >> move.target()) & 1;

    if (quiet) {
        update_history_entry(thread_state.history_moves
                             [position.board[move.origin()]][move.target()]
                             [threat_origin][threat_target],
                             bonus, search_params.H_max_quiet.v);

        for (int last_move_index = 0; last_move_index < LAST_MOVE_COUNTS; last_move_index++) {
            if (last_moves[last_move_index] == NO_INFORMATIVE_MOVE) continue;
            update_history_entry(thread_state.get_continuation_history_entry(last_moves[last_move_index], informative_move),
                                 bonus, search_params.H_max_cont.v);
        }
    }

    else {
        update_history_entry(thread_state.capture_history[winning_capture][position.board[move.origin()]]
                             [position.board[move.target()]][move.target()],
                             bonus, search_params.H_max_noisy.v);
    }

    // Deduct bonus for moves that don't raise alpha
    for (int failed_index = 0; failed_index < static_cast<int>(searched_quiets.size()) - 1; failed_index++) {
        const ScoredMove& temp_scored_move = searched_quiets[failed_index];
        const Move        temp_move        = temp_scored_move.move;

        const bool temp_threat_origin = (position.threats >> temp_move.origin()) & 1;
        const bool temp_threat_target = (position.threats >> temp_move.target()) & 1;

        update_history_entry(thread_state.history_moves
                             [position.board[temp_move.origin()]][temp_move.target()]
                             [temp_threat_origin][temp_threat_target],
                             -bonus, search_params.H_max_quiet.v);

        InformativeMove temp_move_informative = InformativeMove(temp_move, position.board[temp_move.origin()], position.board[temp_move.target()]);

        for (int last_move_index = 0; last_move_index < LAST_MOVE_COUNTS; last_move_index++) {
            if (last_moves[last_move_index] == NO_INFORMATIVE_MOVE) continue;
            update_history_entry(thread_state.get_continuation_history_entry(last_moves[last_move_index], temp_move_informative),
                                 -bonus, search_params.H_max_cont.v);
        }
    }

    for (int failed_index = 0; failed_index < static_cast<int>(searched_noisy.size()) - 1; failed_index++) {
        const ScoredMove& temp_scored_move = searched_noisy[failed_index];
        const Move        temp_move        = temp_scored_move.move;

        assert(temp_move != move);

        if (temp_scored_move.winning_capture == winning_capture) {
            update_history_entry(thread_state.capture_history[temp_scored_move.winning_capture]
                                 [position.board[temp_move.origin()]]
                                 [position.board[temp_move.target()]]
                                 [temp_move.target()],
                                 -bonus, search_params.H_max_noisy.v);
        }
    }
}

// The Quiescence Search function
// This is used to counter the horizon effect in which negamax is unable to resolve
// noisy moves after a certain depth has been reached. The qsearch function will look at remaining captures
// until it reaches a quiet position.
Score qsearch(Engine& engine, Score alpha, Score beta, Ply depth, int thread_id) {

    // Initialize Variables
    Thread_State& thread_state = engine.thread_states[thread_id];
    Position&     position     = thread_state.position;
    Generator&    generator    = thread_state.generators[thread_state.search_ply];

    const bool pv_node = alpha != beta - 1;

    // Check the remaining time
    if (    engine.stopped
        || (thread_id == 0
            && thread_state.current_search_depth >= engine.min_depth
            && (thread_state.node_count & 2047) == 0
            && (engine.check_nodes() || engine.check_time()))) {
        return 0;
    }

    // Probe the transposition table
    TT_Entry    tt_entry{};
    const short tt_return_type = engine.probe_tt_entry_q(thread_id, position.hash_key, alpha, beta, tt_entry);
    const Move  tt_move        = tt_entry.move;
    const bool  tt_pv          = tt_entry.pv_node || pv_node;
    const Score tt_value       = tt_entry.score;

    if (tt_return_type == RETURN_HASH_SCORE) {
        return tt_value;
    }

    // Get the static evaluation of the position
    Score raw_eval = engine.probe_tt_evaluation(position.hash_key);
    if (raw_eval == NO_EVALUATION) raw_eval = engine.evaluate(thread_id);

    const Score eval = thread_state.correct_evaluation(raw_eval);

    // Return the evaluation if we have reached a stand-pat, or we have reached the maximum depth
    if (depth == 0 || eval >= beta) {

        /*
         * TT Eval correction
         * 1. TT probe must have succeeded
         * 2. TT value must exist
         * 3. If tt_entry.flag == HASH_FLAG_EXACT then the condition is passed in all cases
         * 4. If tt_value >= eval then tt_entry.flag must equal HASH_FLAG_LOWER to be true
         * 5. If tt_value <  eval then tt_entry.flag must equal HASH_FLAG_UPPER to be true
         */

        if (tt_return_type == NO_HASH_ENTRY) return eval;

        if (tt_value != SCORE_NONE && tt_entry.flag & (tt_value >= eval ? HASH_FLAG_LOWER : HASH_FLAG_UPPER)) {
            return tt_value;
        }

        return eval;
    }

    alpha = std::max(alpha, eval);

    // Variable to record the hash flag
    short tt_hash_flag = HASH_FLAG_UPPER;

    // Set values for State
    position.set_state(position.state_stack[thread_state.search_ply], thread_state.fifty_move);
    position.state_stack[thread_state.search_ply].static_eval = eval;

    // Variables for getting information about the best score / best move
    Score best_score = eval;
    Move  best_move  = NO_MOVE;

#ifdef SHOW_STATISTICS
    int legal_moves = 0;
#endif

    // Search loop
    for (generator.reset_qsearch(tt_move); generator.stage != Stage::Terminated;) {
        const ScoredMove scored_move = generator.next_move<true>();
        const Move move = scored_move.move;

        const bool winning_capture = scored_move.winning_capture;

        if (move == NO_MOVE) break;
        if (!winning_capture) break;

        // SEE pruning
        if (eval + search_params.QSEE_base.v <= alpha && !get_static_exchange_evaluation(position, move, 1)) {
            best_score = std::max(best_score, eval + search_params.QSEE_base.v);
            continue;
        }

        // Attempt the current pseudo-legal move
        const bool attempt = position.make_move(move, position.state_stack[thread_state.search_ply], thread_state.fifty_move);
        engine.tt_prefetch_read(position.hash_key);

        if (!attempt) {
            position.undo_move(move, position.state_stack[thread_state.search_ply], thread_state.fifty_move);
            continue;
        }

#ifdef SHOW_STATISTICS
        legal_moves++;
#endif

        update_search_nnue(engine, position, position.state_stack[thread_state.search_ply]);

        thread_state.node_count++;
        thread_state.search_ply++;

        const Score return_eval = -qsearch(engine, -beta, -alpha, depth - 1, thread_id);

        thread_state.search_ply--;

        position.undo_move(move, position.state_stack[thread_state.search_ply], thread_state.fifty_move);

        if (engine.stopped) return 0;

        // Update information
        if (return_eval > best_score) {
            best_score = return_eval;
            best_move = move;

            if (return_eval > alpha) {
                alpha = return_eval;
                tt_hash_flag = HASH_FLAG_EXACT;

                constexpr Score bonus = 2;
                if (move.is_capture(position) || move.type() == MOVE_TYPE_EP) {
                    update_history_entry(thread_state.capture_history[winning_capture]
                                         [position.board[move.origin()]]
                                         [position.board[move.target()]]
                                         [move.target()],
                                         bonus, search_params.H_max_noisy.v);
                } else {
                    update_history_entry(thread_state.history_moves
                                         [position.board[move.origin()]][move.target()]
                                         [(position.threats >> move.origin()) & 1]
                                         [(position.threats >> move.target()) & 1],
                                         bonus, search_params.H_max_quiet.v);
                }

                if (return_eval >= beta) {

#ifdef SHOW_STATISTICS
                    if (legal_moves <= FAIL_HIGH_STATS_COUNT) {
                        engine.search_results.qsearch_fail_highs[legal_moves - 1]++;
                    }
#endif

                    engine.record_tt_entry_q(thread_id, position.hash_key, best_score, HASH_FLAG_LOWER, best_move,
                                             raw_eval, tt_pv);
                    return best_score;
                }
            }
        }

    }

    engine.record_tt_entry_q(thread_id, position.hash_key, best_score, tt_hash_flag, best_move,
                             raw_eval, tt_pv);

    return best_score;
}


// The core of the engine, negamax.
// This is a recursive search function based on the minimax algorithm that uses alpha-beta pruning
// among other heuristics.
Score negamax(Engine& engine, Score alpha, Score beta, Ply depth, bool do_null, bool cutnode, int thread_id) {

    // Initialize Variables
    Thread_State& thread_state = engine.thread_states[thread_id];
    Position&     position     = thread_state.position;
    Generator&    generator    = thread_state.generators[thread_state.search_ply];

    const bool root            = !thread_state.search_ply;
    const bool pv_node         = alpha != beta - 1;
    const bool singular_search = position.state_stack[thread_state.search_ply].excluded_move != NO_MOVE;
    const bool null_search     = !do_null && !root;
    bool in_check;

    Score eval     = NO_EVALUATION;
    Score raw_eval = NO_EVALUATION;

    thread_state.selective_depth = std::max(thread_state.search_ply, thread_state.selective_depth);

    // Initialize PV length
    if (thread_id == 0) {
        engine.pv_length[thread_state.search_ply] = thread_state.search_ply;
    }

    // Check the remaining time
    if (engine.stopped || (thread_id == 0 && thread_state.current_search_depth >= engine.min_depth &&
        (thread_state.node_count & 2047) == 0 &&
        (engine.check_nodes() || engine.check_time()))) {
        return 0;
    }

    // Early search exits
    if (!root) {

        // Depth guard
        if (thread_state.search_ply >= MAX_AB_DEPTH - 2 || depth >= MAX_AB_DEPTH) return engine.evaluate(thread_id);

        // Detect repetitions and fifty move rule
        if (thread_state.fifty_move >= 100 || thread_state.detect_repetition()) return 3 - static_cast<int>(thread_state.node_count & 8);

        alpha = std::max(alpha, -MATE_SCORE + thread_state.search_ply);
        beta  = std::min(beta,   MATE_SCORE - thread_state.search_ply);

        if (alpha >= beta) {
            return alpha;
        }
    }

    // Start quiescence search at the start of regular negamax search to counter the horizon effect.
    if (depth <= 0) {
        return qsearch(engine, alpha, beta, engine.max_q_depth, thread_id);
    }

    // Set values for State
    position.set_state(position.state_stack[thread_state.search_ply], thread_state.fifty_move);

    // This count belongs to the path into this node. A reused stack slot can
    // otherwise contain a previous sibling's (or a previous search's) count.
    const int double_extensions = root ? 0 : position.state_stack[thread_state.search_ply].double_extensions;

    // TT probing
    TT_Entry       tt_entry{};
    short          tt_hash_flag   = HASH_FLAG_UPPER;
    const short    tt_return_type = engine.probe_tt_entry(thread_id, position.hash_key, alpha, beta, depth, tt_entry);
    const Move     tt_move        = tt_entry.move;
    const bool     tt_pv          = tt_entry.pv_node || pv_node;
    const Score    tt_value       = tt_entry.score;

    /*
     * TT cutoffs
     * 1. Probing must result in the flag that allows for returning the hash score
     * 2. No cutoff in pv node due to potential failure to detect repetitions in a principal variation
     * 3. No cutoff in singular searches, as you want to check for singularity
     */

    if (tt_return_type == RETURN_HASH_SCORE && !pv_node && !singular_search) return tt_value;

    // Calculate in check
    if (position.state_stack[thread_state.search_ply].in_check != -1)
        in_check = static_cast<bool>(position.state_stack[thread_state.search_ply].in_check);
    else in_check = position.is_attacked(position.get_king_pos(position.side), position.side);

    /*
     * The "improving" heuristic is when the current position has a better static evaluation than the evaluation
     * from a full-move or two plies ago. When this is true, we can be more aggressive with
     * beta-reductions (eval is too high) as we will have more certainty that the position is better;
     * however, we should be less aggressive with alpha-reductions (eval is too low) as we have less certainty
     * that the position is awful.
     */

    // The failing heuristic is the opposite. We are failing when the current evaluation is worse than the
    // previous evaluation by a certain margin.
    bool improving = false;
    bool failing = false;

    // Save the current evaluation
    if (!in_check) {
        // Preserve the original fresh evaluation in exclusion searches.
        // The parent's static_eval already contains a correction.
        if (!singular_search) raw_eval = tt_entry.evaluation;
        if (raw_eval == NO_EVALUATION) raw_eval = engine.evaluate(thread_id);

        eval = thread_state.correct_evaluation(raw_eval);
        position.state_stack[thread_state.search_ply].static_eval = eval;

        /*
         * TT Eval correction
         * 1. TT probe must have succeeded
         * 2. TT value must exist
         * 3. If tt_entry.flag == HASH_FLAG_EXACT then the condition is passed in all cases
         * 4. If tt_value >= eval then tt_entry.flag must equal HASH_FLAG_LOWER to be true
         * 5. If tt_value <  eval then tt_entry.flag must equal HASH_FLAG_UPPER to be true
         */

        if (tt_return_type != NO_HASH_ENTRY && tt_value != SCORE_NONE &&
            tt_entry.flag & (tt_value >= eval ? HASH_FLAG_LOWER : HASH_FLAG_UPPER)) {
            eval = tt_value;
        }

        // Calculate if we are "improving", or "failing"
        if (thread_state.search_ply >= 2) {
            Score past_eval = position.state_stack[thread_state.search_ply - 2].static_eval;

            if (past_eval != NO_EVALUATION) {
                improving = position.state_stack[thread_state.search_ply].static_eval > past_eval;
                failing   = !pv_node &&
                            position.state_stack[thread_state.search_ply].static_eval < past_eval - (60 + 40 * depth);
            }
        }
    }

    // Forward Pruning Methods
    if (!pv_node && !in_check && !singular_search && abs(beta) < MATE_BOUND) {

        // Reverse Futility Pruning
        // If the last move was very bad, such that the static evaluation - a margin is still greater
        // than the opponent's best score, then return the static evaluation.
        if (   depth <= search_params.RFP_depth.v
            && eval - search_params.RFP_margin.v * (depth - improving) >= beta) {
            return (eval + beta) / 2;
        }

        // Null move pruning
        // We give the opponent an extra move and if they are not able to make their position
        // any better, then our position is too good, and we don't need to search any deeper.
        if (   depth >= search_params.NMP_depth.v
            && do_null
            && eval >= position.state_stack[thread_state.search_ply].static_eval
            && eval >= beta
            && position.state_stack[thread_state.search_ply].static_eval >=
               beta + search_params.NMP_condition_base.v -
               (search_params.NMP_condition_depth.v + improving * search_params.NMP_condition_improving.v) * depth
            && position.get_non_pawn_material_count() >= 1 + (depth >= 10)) {

            // Adaptive NMP
            int reduction = search_params.NMP_base.v +
                            depth / search_params.NMP_depth_divisor.v +
                            std::clamp((eval - beta) / search_params.NMP_eval_divisor.v, -1, 3);

            position.make_null_move(position.state_stack[thread_state.search_ply], thread_state.fifty_move);

            thread_state.search_ply++;
            thread_state.game_ply++;
            position.state_stack[thread_state.search_ply].double_extensions = double_extensions;

            // zero window search with reduced depth
            Score return_eval = -negamax(engine, -beta, -beta + 1, depth - reduction, false, !cutnode, thread_id);

            thread_state.game_ply--;
            thread_state.search_ply--;
            position.undo_null_move(position.state_stack[thread_state.search_ply], thread_state.fifty_move);

            if (return_eval >= beta) {
                if (return_eval >= MATE_BOUND) return beta;
                if (depth <= 15) return return_eval;

                Score verification_eval = negamax(engine, beta - 1, beta, depth - reduction, false, cutnode, thread_id);
                if (verification_eval > beta) return return_eval;
            }
        }
    }

    // Internal Iterative Reduction. Based on Rebel's idea
    if (tt_move == NO_MOVE && depth >= search_params.IIR_base_depth.v) {
        depth -= 1 + pv_node;
    }

    bool tt_move_noisy = false;

    // Used for the continuation history heuristic
    InformativeMove last_moves[LAST_MOVE_COUNTS] = {};

    for (int last_move_index = 0; last_move_index < LAST_MOVE_COUNTS; last_move_index++) {
        int last_move_ply = LAST_MOVE_PLIES[last_move_index];

        last_moves[last_move_index] = NO_INFORMATIVE_MOVE;
        if (thread_state.search_ply >= last_move_ply) {
            last_moves[last_move_index] = position.state_stack[thread_state.search_ply - last_move_ply].move;
        }
    }

    auto& searched_quiets = thread_state.searched_quiets[thread_state.search_ply];
    auto& searched_noisy  = thread_state.searched_noisy [thread_state.search_ply];

    searched_quiets.clear();
    searched_noisy.clear();

    // Best score for fail soft, and best move for tt
    Score best_score = -SCORE_INF;
    Move  best_move  = NO_MOVE;

    // Other information for pruning / reductions
    int alpha_raised_count = 0;
    int legal_moves        = 0;

#ifdef SHOW_STATISTICS
    if (tt_return_type != NO_HASH_ENTRY) {
        if (tt_entry.flag == HASH_FLAG_EXACT) engine.search_results.tt_exact_count++;
        else if (tt_entry.flag == HASH_FLAG_UPPER) {
            engine.search_results.tt_all_count++;
            int diff = std::clamp(abs(depth - tt_entry.depth), 0, 9);
            engine.search_results.tt_all_count_diffs[diff]++;
        }
        else engine.search_results.tt_cut_count++;
    }

    if (tt_pv) engine.search_results.tt_pv_count++;
    else       engine.search_results.non_tt_pv_count++;

#endif

    const bool gen_all = tt_pv || tt_entry.flag == HASH_FLAG_EXACT;

    for (generator.reset_negamax(tt_move, gen_all, last_moves); generator.stage != Stage::Terminated;) {

        const ScoredMove scored_move = generator.next_move<false>();
        const Move       move        = scored_move.move;

        if (move == NO_MOVE) break;

#ifdef SHOW_STATISTICS
        if (tt_return_type != NO_HASH_ENTRY) {
            if (tt_entry.flag == HASH_FLAG_EXACT) engine.search_results.tt_exact_moves_iterated++;
            else if (tt_entry.flag == HASH_FLAG_UPPER) {
                engine.search_results.tt_all_moves_iterated++;
                int diff = std::clamp(abs(depth - tt_entry.depth), 0, 9);
                engine.search_results.tt_all_moves_iterated_diffs[diff]++;
            }
            else engine.search_results.tt_cut_moves_iterated++;
        }

        if (tt_pv) engine.search_results.tt_pv_moves_iterated++;
        else       engine.search_results.non_tt_pv_moves_iterated++;
#endif

        const InformativeMove informative_move = InformativeMove(move, position.board[move.origin()], position.board[move.target()]);
        const Score           move_score       = move == tt_move ? static_cast<Score>(MO_Margin::TT) : scored_move.score;
        const bool            winning_capture  = scored_move.winning_capture;
        const bool            quiet            = !move.is_capture(position) && move.type() != MOVE_TYPE_EP;

        // Skip excluded moves
        if (    root
            && (thread_state.excluded_root_moves.contains(move.internal_move())
                || !engine.root_moves.contains(move.internal_move()))) continue;

        if (move == position.state_stack[thread_state.search_ply].excluded_move) continue;
        if (move == tt_move) tt_move_noisy = !quiet;

        if (quiet) searched_quiets.push_back(scored_move);
        else searched_noisy.push_back(scored_move);

        Score move_history_score = quiet ?
                                        // Quiet Histories
                                        thread_state.history_moves[position.board[move.origin()]][move.target()]
                                                                  [(position.threats >> move.origin()) & 1]
                                                                  [(position.threats >> move.target()) & 1] :
                                        // Capture Histories
                                        thread_state.capture_history
                                        [winning_capture][position.board[move.origin()]][position.board[move.target()]][move.target()];

        if (quiet) {
            for (int last_move_index = 0; last_move_index < LAST_MOVE_COUNTS; last_move_index++) {
                if (last_moves[last_move_index] == NO_INFORMATIVE_MOVE) continue;
                move_history_score += thread_state.get_continuation_history_entry(last_moves[last_move_index], informative_move);
            }
        }

        // Pruning
        if (!root && legal_moves >= 1 && abs(best_score) < MATE_BOUND && !engine.datagen) {
            // Late Move Pruning
            if (   !pv_node
                && depth <= search_params.LMP_depth.v
                && legal_moves >= depth * search_params.LMP_margin.v) break;

            // Quiet Late Move Pruning
            if (   !pv_node
                && quiet
                && legal_moves >= search_params.LMP_margin_quiet.v + depth * depth / (1 + !improving + failing)) break;

            // Futility Pruning
            if (   !pv_node
                && quiet
                && depth <= search_params.FP_depth.v
                && position.state_stack[thread_state.search_ply].static_eval
                   + (depth - !improving) * search_params.FP_multiplier.v + search_params.FP_margin.v <= alpha) break;

            // History Pruning
            if (   !pv_node
                && (quiet || !winning_capture)
                && depth <= search_params.history_pruning_depth.v
                && move_history_score <= (depth + improving) * -search_params.history_pruning_divisor.v) continue;

            // SEE Pruning
            if (depth <= (search_params.SEE_base_depth.v +
                          search_params.SEE_noisy_depth.v * !quiet +
                          search_params.SEE_pv_depth.v * pv_node)
                 && legal_moves >= search_params.SEE_base_moves.v
                 && move_history_score <= search_params.SEE_base_history.v
                 && !get_static_exchange_evaluation(position, move,
                                                    (quiet ? -search_params.SEE_quiet_multiplier.v :
                                                             -search_params.SEE_noisy_multiplier.v) * depth))
                continue;

        }

        const Color original_side = position.side;

        // Make the move
        const bool attempt = position.make_move(move, position.state_stack[thread_state.search_ply], thread_state.fifty_move);
        engine.tt_prefetch_read(position.hash_key);

        if (!attempt) {
            position.undo_move(move, position.state_stack[thread_state.search_ply], thread_state.fifty_move);
            continue;
        }

        thread_state.node_count++;

        Ply extension = 0;

        // Pawn going to 7th rank must be passed
        const bool passed_pawn = get_piece_type(informative_move.selected()) == PAWN
                                 && static_cast<int>(rank_of(move.target())) == 6 - 5 * original_side;
        const bool queen_promotion = move.type() == MOVE_TYPE_PROMOTION
                                     && static_cast<PieceType>(move.promotion_type() + 1) == QUEEN;

        // Checking for singularity
        if (   !root
            && depth >= search_params.SE_base_depth.v
            && move == tt_move
            && tt_entry.depth >= depth - 2
            && tt_entry.flag != HASH_FLAG_UPPER
            && position.state_stack[thread_state.search_ply].excluded_move == NO_MOVE
            && abs(tt_entry.score) < MATE_BOUND) {

            position.undo_move(move, position.state_stack[thread_state.search_ply], thread_state.fifty_move);

            const int singular_beta = tt_entry.score - depth;

            thread_state.search_ply++;

            position.state_stack[thread_state.search_ply].excluded_move = move;
            position.state_stack[thread_state.search_ply].double_extensions = double_extensions;
            const Score return_eval = negamax(engine, singular_beta - 1, singular_beta, (depth - 1) / 2,
                                              false, cutnode, thread_id);
            position.state_stack[thread_state.search_ply].excluded_move = NO_MOVE;

            thread_state.search_ply--;

            // Singular Extensions
            if (return_eval < singular_beta) {
                extension++;

                // Double Extension
                if (   !pv_node
                    && return_eval < singular_beta - search_params.SE_dext_margin.v
                    && double_extensions <= search_params.SE_dext_limit.v)
                    extension++;
            }

            // Multi-cut Pruning
            else if (return_eval >= beta) {
                return return_eval;
            }

            else if (tt_entry.score >= beta || tt_entry.score <= alpha) {
                extension--;
            }

            position.make_move(move, position.state_stack[thread_state.search_ply], thread_state.fifty_move);
        }

        else if (move_score >= 0 && (passed_pawn || queen_promotion)) extension++;

        else if (in_check) extension++;

        extension = std::min<Ply>(extension, std::min<Ply>(2, MAX_AB_DEPTH - 1 - depth));

        position.state_stack[thread_state.search_ply + 1].double_extensions = double_extensions + (extension == 2);

        Ply new_depth = depth + extension - 1;

        // Prepare for recursive searching
        update_search_nnue(engine, position, position.state_stack[thread_state.search_ply]);

        const bool move_gives_check = position.is_attacked(position.get_king_pos(position.side), position.side);
        const bool is_killer_move   = informative_move == thread_state.killer_moves[0][thread_state.search_ply] ||
                                      informative_move == thread_state.killer_moves[1][thread_state.search_ply];
        const bool interesting      = passed_pawn || queen_promotion || move_gives_check || is_killer_move;

        position.state_stack[thread_state.search_ply + 1].in_check = static_cast<int>(move_gives_check);
        thread_state.search_ply++;
        thread_state.game_ply++;
        thread_state.repetition_table[thread_state.game_ply] = position.hash_key;

        Score      return_eval   = -SCORE_INF;
        uint64_t   current_nodes = thread_state.node_count;
        int        reduction     = 0;
        bool       full_depth_zero_window;

        // Late Move Reductions (LMR)
        // The idea that if moves are ordered well, then moves that are searched
        // later shouldn't be as good, and therefore we don't need to search them to a very high depth
        if (   legal_moves >= 1 + root + pv_node
            && depth >= 3
            && (quiet || !winning_capture)) {

            // Get the base reduction based on depth and moves searched
            reduction = engine.LMR_REDUCTIONS_QUIET[depth][std::min(legal_moves, 63)];

            reduction -= !quiet;

            // Fewer reductions if we are in a pv node, since moves are likely to be better and more important
            reduction -= pv_node;
            reduction -= tt_pv;

            // Fewer reductions when improving, since the current node and moves searched in it are more important
            reduction -= improving;
            reduction += failing;

            // Fewer reductions for interesting moves which we define above
            reduction -= interesting;

            // Do not reduce moves as much if we are in check, because the position is possibly volatile
            reduction -= in_check;

            // Scale the reduction based on the move's history score
            reduction -= move_history_score / search_params.LMR_history_divisor.v;

            // Scale reductions based on how many moves have already raised alpha
            reduction += static_cast<int>(static_cast<double>(alpha_raised_count) * (0.5 + 0.5 * tt_move_noisy));

            // Reduce more on cutnodes
            reduction += cutnode;

            // Clamp the LMR depth
            reduction = std::clamp<Ply>(reduction, 0, new_depth - 1);
            auto lmr_depth = new_depth - reduction;

            // Recursively search
            return_eval = -negamax(engine, -alpha - 1, -alpha, lmr_depth, true, true, thread_id);

            // Check if we need to search at full depth with a zero window
            full_depth_zero_window = return_eval > alpha && lmr_depth != new_depth;
        }

        else {
            // Check if we need to search at full depth with a zero window
            full_depth_zero_window = !pv_node || legal_moves >= 1;
        }

        // Search at a full depth with a zero window
        // The zero window is a type of assumption that the current move being searched will not raise alpha,
        // which is why the bounds are [-alpha - 1, -alpha] instead of [-beta, -alpha]
        if (full_depth_zero_window) {
            if (return_eval != -SCORE_INF) {
                new_depth += return_eval >= best_score + search_params.deeper_margin.v;  // Deeper Search
                new_depth -= return_eval <  best_score + new_depth;                      // Shallower Search
            }

            return_eval = -negamax(engine, -alpha - 1, -alpha, new_depth, true, !cutnode, thread_id);
        }

        // Search to a full depth at normal bounds if necessary
        if (   return_eval == -SCORE_INF
            || (pv_node && ((return_eval > alpha && return_eval < beta)
            || legal_moves == 0))) {
            return_eval = -negamax(engine, -beta, -alpha, new_depth, true, false, thread_id);
        }

        // Undo the move and other changes
        thread_state.game_ply--;
        position.state_stack[thread_state.search_ply].in_check = -1;
        thread_state.search_ply--;

        position.undo_move(move, position.state_stack[thread_state.search_ply], thread_state.fifty_move);

        // Return early if the engine is stopped in order to prevent changes
        if (engine.stopped) return 0;

        // Update legal move count
        legal_moves++;

        // This move is better than other moves searched
        if (return_eval > best_score) {
            best_score = return_eval;
            best_move  = move;

            // Calculate nodes for each move for time management scaling
            if (root && thread_id == 0) {
                engine.node_table[position.board[best_move.origin()]][best_move.target()]
                    += thread_state.node_count - current_nodes;
            }

            // Only the root move is consumed in single-PV, silent searches.
            if (engine.root_only()) {
                if (root && thread_id == 0) engine.pv_table[0][0] = move;
            } else if (thread_id == 0) {
                engine.pv_table[thread_state.search_ply][thread_state.search_ply] = move;

                for (int next_ply = thread_state.search_ply + 1; next_ply < engine.pv_length[thread_state.search_ply + 1]; next_ply++) {
                    engine.pv_table[thread_state.search_ply][next_ply] = engine.pv_table[thread_state.search_ply + 1][next_ply];
                }

                engine.pv_length[thread_state.search_ply] = engine.pv_length[thread_state.search_ply + 1];
            }

            // The move has raised alpha
            if (return_eval > alpha) {
                alpha_raised_count++;
                alpha = return_eval;

                // We have found a better move that increased achieved us an exact score
                tt_hash_flag = HASH_FLAG_EXACT;

                // History Heuristic for move ordering
                int depth_adjusted = depth + (alpha >= eval);
                Score bonus   = depth_adjusted * (depth_adjusted + 1 + null_search + pv_node + improving) - 1;

                update_histories(thread_state, informative_move, last_moves, quiet, winning_capture, bonus);

#ifdef SHOW_STATISTICS
                engine.search_results.alpha_raised_count++;
                if (legal_moves <= ALPHA_RAISE_STATS_COUNT) {
                    engine.search_results.search_alpha_raises[legal_moves-1]++;
                }
#endif

                // Alpha - Beta cutoff. We have failed high here.
                if (return_eval >= beta) {

#ifdef SHOW_STATISTICS
                    if (legal_moves <= FAIL_HIGH_STATS_COUNT) engine.search_results.search_fail_highs[legal_moves-1]++;
                    if (move == tt_move) engine.search_results.search_fail_high_types[0]++;
                    else if (informative_move == thread_state.killer_moves[0][thread_state.search_ply]) engine.search_results.search_fail_high_types[1]++;
                    else if (informative_move == thread_state.killer_moves[1][thread_state.search_ply]) engine.search_results.search_fail_high_types[2]++;
                    else if (quiet) engine.search_results.search_fail_high_types[3]++;
                    else if (!winning_capture) engine.search_results.search_fail_high_types[4]++;
                    else engine.search_results.search_fail_high_types[5]++;
#endif

                    // Killer Heuristic for move ordering
                    if (quiet) {
                        if (!null_search || thread_state.killer_moves[0][thread_state.search_ply] == NO_INFORMATIVE_MOVE) {
                            thread_state.killer_moves[1][thread_state.search_ply] = thread_state.killer_moves[0][thread_state.search_ply];
                            thread_state.killer_moves[0][thread_state.search_ply] = informative_move;
                        } else {
                            thread_state.killer_moves[1][thread_state.search_ply] = informative_move;
                        }
                    }

                    tt_hash_flag = HASH_FLAG_LOWER;
                    break;
                }
            }
        }
    }

    if (legal_moves == 0) {
        if (singular_search) return alpha;
        if (!in_check) return 0;
        else return -MATE_SCORE + thread_state.search_ply;
    }

    if (!singular_search) {
        if (!in_check
            && (best_move == NO_MOVE || !(best_move.is_capture(position) || best_move.type() == MOVE_TYPE_EP))
            && !(tt_hash_flag == HASH_FLAG_LOWER && best_score <= position.state_stack[thread_state.search_ply].static_eval)
            && !(tt_hash_flag == HASH_FLAG_UPPER && best_score >= position.state_stack[thread_state.search_ply].static_eval)) {
            thread_state.update_correction_history_score(depth, best_score - position.state_stack[thread_state.search_ply].static_eval);
        }

        engine.record_tt_entry(thread_id, position.hash_key, best_score, tt_hash_flag, best_move, depth,
                               raw_eval, tt_pv);
    }

    return best_score;
}


void print_thinking(Engine& engine, NodeType node, Score best_score, int pv_number, int thread_id) {

    Thread_State& thread_state = engine.thread_states[thread_id];
    Position&     position     = thread_state.position;

    if (!engine.print_thinking) return;

    Ply depth = thread_state.current_search_depth;

    // Calculate the elapsed time and NPS
    auto end_time = std::chrono::high_resolution_clock::now();
    auto end_int  = std::chrono::duration_cast<std::chrono::milliseconds>
            (std::chrono::time_point_cast<std::chrono::milliseconds>(end_time).time_since_epoch()).count();

    uint64_t elapsed_time = end_int - engine.start_time;
    elapsed_time          = std::max<uint64_t>(elapsed_time, 1);

    uint64_t total_nodes = 0;
    for (Thread_State& thread_state_i : engine.thread_states) {
        total_nodes += thread_state_i.node_count;
    }

    auto nps = static_cast<uint64_t>(static_cast<double>(total_nodes) /
                                    (static_cast<double>(elapsed_time) / 1000.0));

    // Format the scores for printing to UCI
    best_score = normalize_score(best_score, thread_state.get_full_game_ply());

    Score  format_score = best_score;
    std::string string_score = "cp ";

    if (abs(best_score) >= MATE_BOUND) {
        string_score = "mate ";
        format_score = best_score >= MATE_BOUND ?
                       ( MATE_SCORE - best_score) / 2 + 1 :
                       (-MATE_SCORE - best_score) / 2;
    }

    string_score += std::to_string(format_score);

    // Identify the type of node / bound if necessary
    if      (node == Lower_Node) string_score += " lowerbound";
    else if (node == Upper_Node) string_score += " upperbound";

    // PV information
    std::string pv_line;

    // If the depth is low, or we are printing a PV line from a failed aspiration search,
    // then only store a limited number of moves in the PV line
    int max_pv_length = engine.pv_length[0];
    if (depth <= 12 || node == Lower_Node || node == Upper_Node) {
        max_pv_length = std::min(max_pv_length, 1 + max_pv_length / 3);
    }

    // Get the PV line
    Color original_side = position.side;
    for (int c = 0; c < max_pv_length; c++) {
        pv_line += engine.pv_table[0][c].get_uci(position);
        pv_line += " ";
        position.side = ~position.side;
    }
    position.side = original_side;

    // Print the UCI search information
    std::cout << "info multipv " << pv_number + 1
              << " depth " << depth << " seldepth " << thread_state.selective_depth
              << " score " << string_score;

    if (engine.show_wdl) {
        if (best_score >= MATE_BOUND) std::cout << " wdl 1000 0 0";
        else if (best_score <= -MATE_BOUND) std::cout << " wdl 0 0 1000";
        else {
            auto [win, draw, loss] = get_wdl(best_score, thread_state.get_full_game_ply());
            std::cout << " wdl " << win << " " << draw << " " << loss;
        }
    }

    std::cout << " time " << elapsed_time
              << " nodes " << total_nodes << " nps " << nps
              << " pv " << pv_line << std::endl;

}


Score aspiration_window(Engine& engine, Score previous_score, Ply& asp_depth, Move& best_move, int thread_id) {

    Thread_State& thread_state = engine.thread_states[thread_id];

    Score alpha = -SCORE_INF;
    Score beta  = SCORE_INF;
    Score delta = std::max(6 + static_cast<int>(85 / (asp_depth - 2)), search_params.ASP_delta_min.v);

    Ply depth = thread_state.current_search_depth;

    if (depth >= MINIMUM_ASP_DEPTH) {
        alpha = std::max(previous_score - delta, -SCORE_INF);
        beta  = std::min(previous_score + delta,  SCORE_INF);
    }

    Score return_eval = 0;
    while (true) {

        // Completely expand the bounds once they have exceeded a certain score
        if (alpha <= -1000) alpha = -SCORE_INF;
        if (beta  >=  1000) beta  =  SCORE_INF;

        return_eval = negamax(engine, alpha, beta, depth, false, false, thread_id);

        if (engine.stopped) break;

        // The aspiration window search has failed low.
        // The position is probably worse than we expect, so both alpha and beta should be relaxed.
        // Alpha will be relaxed with delta while beta will be skewed towards alpha.
        if (return_eval <= alpha) {
            alpha = std::max(alpha - delta, -SCORE_INF);
            beta  = (search_params.ASP_alpha_scaler.v * alpha + search_params.ASP_beta_scaler.v * beta) /
                    (search_params.ASP_alpha_scaler.v + search_params.ASP_beta_scaler.v);
            depth = thread_state.current_search_depth;

            asp_depth--;
            asp_depth = std::max<Ply>(6, asp_depth);

            // A fail-low doesn't replace the selected move. Don't publish a
            // different PV that could still be visible if the retry is stopped.
            if (thread_id == 0 && depth >= 18 && engine.pv_table[0][0] == best_move)
                print_thinking(engine, Upper_Node, return_eval, 0, thread_id);
        }

        // The aspiration window search has failed high.
        // The position is probably better than we expect, so we can be more aggressive with aspiration windows
        // and only relax the beta bound while also reducing depth.
        else if (return_eval >= beta) {
            beta  = std::min(beta + delta, SCORE_INF);
            depth = std::max(engine.min_depth,
                             static_cast<Ply>(static_cast<int>(depth) - (return_eval < MATE_BOUND)));

            asp_depth--;
            asp_depth = std::max<Ply>(6, asp_depth);

            if (thread_id == 0) {
                // A fail-high can change bestmove even if the retry never
                // finishes. Report the new PV before the retry overwrites it.
                const Move candidate = engine.pv_table[0][0];
                if (depth >= 18 || candidate != best_move)
                    print_thinking(engine, Lower_Node, return_eval, 0, thread_id);
                best_move = candidate;
            }
        }

        // We have achieved an exact node where the score was between alpha and beta.
        // We are certain of our score and can now safely return.
        else {
            if (thread_id == 0) {
                best_move = engine.pv_table[0][0];
                print_thinking(engine, Exact_Node, return_eval, 0, thread_id);
            }
            break;
        }

        // Increase delta in the case that we must re-search the aspiration windows multiple times.
        delta += delta * search_params.ASP_delta_scaler.v / search_params.ASP_delta_divisor.v;
    }

    return return_eval;
}


Score multi_pv_search(Engine& engine, Score previous_score, Ply& asp_depth, Move& best_move, int thread_id) {
    Thread_State& thread_state = engine.thread_states[thread_id];
    Position&     position     = thread_state.position;

    thread_state.excluded_root_moves.clear();

    position.clear_state_stack();
    int main_score = aspiration_window(engine, previous_score, asp_depth, best_move, thread_id);

    thread_state.excluded_root_moves.insert(best_move.internal_move());

    Ply depth = thread_state.current_search_depth;

    int alternate_pvs = std::min(engine.multi_pv, static_cast<int>(engine.root_moves.size()));
    for (int i = 1; i < alternate_pvs; i++) {
        int pv_score = negamax(engine, -SCORE_INF, SCORE_INF, depth, false, false, thread_id);

        if (engine.stopped) break;

        if (thread_id == 0) print_thinking(engine, Exact_Node, pv_score, i, thread_id);
        thread_state.excluded_root_moves.insert(engine.pv_table[0][0].internal_move());
    }

    thread_state.excluded_root_moves.clear();

    return main_score;
}


void iterative_search(Engine& engine, int thread_id) {

    Thread_State& thread_state = engine.thread_states[thread_id];
    Position&     position     = thread_state.position;

    thread_state.thread_id = thread_id;
    thread_state.reset_generators();
    thread_state.terminated = false;

    // Initialize variables
    Score previous_score = 0;
    Ply   running_depth  = 1;
    Ply   asp_depth      = 6;

    uint64_t   original_soft_time_limit = engine.soft_time_limit;
    Move       best_move                = NO_MOVE;
    Score      low_depth_score          = 0;

    while (running_depth <= engine.max_depth) {
        thread_state.current_search_depth = running_depth;

        // Run a search with aspiration window bounds
        previous_score = multi_pv_search(engine, previous_score, asp_depth, best_move, thread_id);

        // Update information when engine has finished a search (it hasn't stopped in the middle of a search)
        if (thread_id == 0 && !engine.stopped) engine.search_results.score = previous_score;

        if (thread_id == 0) {
            if (running_depth <= 4) low_depth_score = previous_score;

            if (running_depth >= 8) {
                auto best_node_percentage =
                        static_cast<double>(engine.node_table[position.board[best_move.origin()]] [best_move.target()]) /
                        static_cast<double>(thread_state.node_count);

                double node_scaling_factor = ((search_params.TM_node_margin.v / 100.0) - best_node_percentage) *
                                              (search_params.TM_node_scalar.v / 100.0);

                Score score_difference = previous_score - low_depth_score;
                score_difference = abs(std::clamp(score_difference,
                                                  -search_params.TM_score_min.v,
                                                  search_params.TM_score_max.v));

                double score_scaling_factor = (search_params.TM_score_base.v / 100.0) +
                                              (score_difference / static_cast<double>(search_params.TM_score_divisor.v));

                engine.soft_time_limit = static_cast<uint64_t>(static_cast<double>(original_soft_time_limit)
                        * node_scaling_factor
                        * score_scaling_factor);

                // std::cout << "Soft Time Limit changed to: " << engine.soft_time_limit << std::endl;
            }


            // Calculate the elapsed time
            auto end_time = std::chrono::high_resolution_clock::now();
            uint64_t elapsed_time = std::chrono::duration_cast<std::chrono::milliseconds>
                     (std::chrono::time_point_cast<std::chrono::milliseconds>(end_time).time_since_epoch()).count()
                     - engine.start_time;

            elapsed_time = std::max<uint64_t>(elapsed_time, 1);

            // Stop the engine when we have exceeded the soft time limit
            if (running_depth >= engine.min_depth && thread_id == 0) {
                if (elapsed_time >= engine.soft_time_limit) engine.stopped = true;
            }

            // Check remaining nodes to be searched
            uint64_t total_nodes = 0;
            for (Thread_State& thread_state_i : engine.thread_states) {
                total_nodes += thread_state_i.node_count;
            }

            if (engine.soft_node_limit && total_nodes >= engine.soft_node_limit) engine.stopped = true;
        }

        // End the search when the engine has stopped running
        if (engine.stopped || running_depth == engine.max_depth) {
            break;
        }

        // Increase the aspiration depth for aspiration bounds scaling
        if (running_depth >= 6) {
            asp_depth++;
        }

        // Increase search depth
        running_depth++;
    }

    uint64_t total_nodes = 0;
    for (Thread_State& thread_state_i : engine.thread_states) {
        total_nodes += thread_state_i.node_count;
    }

    engine.search_results.depth_reached = running_depth;
    engine.search_results.node_count    = total_nodes;
    engine.search_results.best_move     = best_move;

    if (thread_id == 0 && engine.print_thinking) {
        // An immediate stop may arrive before depth one has produced a move.
        if (best_move == NO_MOVE && !engine.root_moves.empty())
            best_move = Move(*engine.root_moves.begin());
#ifdef SF_STUDY
        // Final counts include any interrupted iteration. The score is from
        // the last completed iteration, before UCI normalization and WDL.
        std::cout << "info string sfchecks " << engine.study_checks << '\n'
                  << "info string sfstats nodes " << total_nodes
                  << " calls " << engine.study_calls
                  << " raw " << engine.search_results.score << '\n';
#endif
        std::cout << "bestmove " << (best_move == NO_MOVE ? "0000" : best_move.get_uci(position)) << std::endl;
    }

    thread_state.terminated = true;
}


void lazy_smp_search(Engine& engine) {

    std::vector<std::thread> search_threads;

    for (int thread_id = 1; thread_id < engine.num_threads; thread_id++) {
        engine.thread_states[thread_id] = engine.thread_states[0];
        engine.thread_states[thread_id].position.ensure_stable();
        search_threads.emplace_back(iterative_search, std::ref(engine), thread_id);
    }

    iterative_search(engine, 0);

    for (int thread_id = engine.num_threads - 1; thread_id >= 1; thread_id--) {
        search_threads[thread_id - 1].join();
    }

#ifdef SHOW_STATISTICS
    print_statistics(engine.search_results);
#endif

}


void search(Engine& engine) {
    engine.reset();
    engine.stopped = false;
    search_prepared(engine);
}


void search_prepared(Engine& engine) {
    Thread_State& thread_state = engine.thread_states[0];
    Position&     position     = thread_state.position;

    auto start_time   = std::chrono::high_resolution_clock::now();
    engine.start_time = std::chrono::duration_cast<std::chrono::milliseconds>
            (std::chrono::time_point_cast<std::chrono::milliseconds>(start_time).time_since_epoch()).count();

    FixedVector<ScoredMove, MAX_MOVES> scored_moves;
    position.get_pseudo_legal_moves<Movegen::All, true>(scored_moves);
    position.set_state(position.state_stack[0], thread_state.fifty_move);

    for (ScoredMove scored_move : scored_moves) {
        bool attempt = position.make_move(scored_move.move, position.state_stack[0], thread_state.fifty_move);
        position.undo_move(scored_move.move, position.state_stack[0], thread_state.fifty_move);

        if (attempt) engine.root_moves.insert(scored_move.move.internal_move());
    }

    lazy_smp_search(engine);
}


void print_statistics(SearchResults& res) {


    std::cout << "------------------- SEARCH STATISTICS -------------------\n\n\n";

    std::cout << "Total Nodes Searched: " << res.node_count << "\n";
    std::cout << "Average Nodes Searched: " << res.node_count / res.num_searches << "\n\n";

    std::cout << "Average Branching Factor: " <<
              pow(res.node_count / res.num_searches, 1.0/res.depth_reached) << "\n\n";

    std::cout << "Average # of times alpha is raised per node: " <<
              static_cast<double>(res.alpha_raised_count) / static_cast<double>(res.node_count)
              << "\n\n";

    uint64_t tt_node_count = res.tt_exact_count + res.tt_all_count + res.tt_cut_count;
    uint64_t pv_node_count = res.tt_pv_count + res.non_tt_pv_count;

    std::cout << "Proportion of Exact Nodes: " << static_cast<double>(res.tt_exact_count) / tt_node_count << "\n";
    std::cout << "Proportion of All Nodes: " << static_cast<double>(res.tt_all_count) / tt_node_count << "\n";
    std::cout << "Proportion of Cut Nodes: " << static_cast<double>(res.tt_cut_count) / tt_node_count << "\n";
    std::cout << "Proportion of TTPV Nodes: " << static_cast<double>(res.tt_pv_count) / pv_node_count << "\n\n";

    std::cout << "Average # of Moves Iterated in Exact Nodes: " << static_cast<double>(res.tt_exact_moves_iterated) / res.tt_exact_count << "\n";
    std::cout << "Average # of Moves Iterated in All Nodes: " << static_cast<double>(res.tt_all_moves_iterated) / res.tt_all_count << "\n";
    std::cout << "Average # of Moves Iterated in Cut Nodes: " << static_cast<double>(res.tt_cut_moves_iterated) / res.tt_cut_count << "\n";
    std::cout << "Average # of Moves Iterated in TTPV Nodes: " << static_cast<double>(res.tt_pv_moves_iterated) / res.tt_pv_count << "\n";
    std::cout << "Average # of Moves Iterated in Non-TTPV Nodes: " << static_cast<double>(res.non_tt_pv_moves_iterated) / res.non_tt_pv_count << "\n\n";

    for (int diff = 0; diff < 10; diff++) {
        std::cout << "Average # of Moves Iterated in All Nodes at Diff " << diff << " : " << static_cast<double>(res.tt_all_moves_iterated_diffs[diff]) / res.tt_all_count_diffs[diff] << "\n";
    }
    std::cout << "\n";

    uint64_t search_total = 0;
    for (unsigned long long e : res.search_alpha_raises) {
        search_total += e;
    }

    for (int i = 0; i < ALPHA_RAISE_STATS_COUNT; i++) {
        uint64_t e = res.search_alpha_raises[i];
        std::cout << "search alpha raises at index " << i << ": " << double(e) / double(search_total) * 100 << "%" << std::endl;
    }

    std::cout << "\n";

    uint64_t qsearch_total = 0;
    search_total = 0;
    for (int i = 0; i < FAIL_HIGH_STATS_COUNT; i++) {
        uint64_t qe = res.qsearch_fail_highs[i];
        uint64_t e = res.search_fail_highs[i];
        qsearch_total += qe;
        search_total += e;
    }
    for (int i = 0; i < FAIL_HIGH_STATS_COUNT; i++) {
        uint64_t e = res.qsearch_fail_highs[i];
        std::cout << "q-search fail high at index " << i << ": " << double(e) / double(qsearch_total) * 100 << "%" << std::endl;
    }

    std::cout << "\n";

    for (int i = 0; i < FAIL_HIGH_STATS_COUNT; i++) {
        uint64_t e = res.search_fail_highs[i];
        std::cout << "search fail high at index " << i << ": " << double(e) / double(search_total) * 100 << "%" << std::endl;
    }

    std::cout << "\n";

    uint64_t total_fail_highs = 0;
    for (uint64_t e : res.search_fail_high_types) total_fail_highs += e;

    std::cout << "TT move fail highs: " << res.search_fail_high_types[0] << " percentage: " <<
              double(res.search_fail_high_types[0]) / double(total_fail_highs) * 100 << "%\n";
    std::cout << "Killer move 1 fail highs: " << res.search_fail_high_types[1] << " percentage: " <<
              double(res.search_fail_high_types[1]) / double(total_fail_highs) * 100 << "%\n";
    std::cout << "Killer move 2 fail highs: " << res.search_fail_high_types[2] << " percentage: " <<
              double(res.search_fail_high_types[2]) / double(total_fail_highs) * 100 << "%\n";
    std::cout << "Quiet move fail highs: " << res.search_fail_high_types[3] << " percentage: " <<
              double(res.search_fail_high_types[3]) / double(total_fail_highs) * 100 << "%\n";
    std::cout << "Bad Noisy move fail highs: " << res.search_fail_high_types[4] << " percentage: " <<
              double(res.search_fail_high_types[4]) / double(total_fail_highs) * 100 << "%\n";
    std::cout << "Good Noisy move fail highs: " << res.search_fail_high_types[5] << " percentage: " <<
              double(res.search_fail_high_types[5]) / double(total_fail_highs) * 100 << "%\n";

    std::cout << "\n\n---------------------------------------------------------" << std::endl;
}


void print_search_tuning_config() {
    for (auto& param : search_params.all_parameters) {
        std::cout << param->name << ", "
                  << "int, "
                  << param->v << ", "
                  << param->min << ", "
                  << param->max << ", "
                  << param->step << ", "
                  << learning_rate << std::endl;
    }
}

