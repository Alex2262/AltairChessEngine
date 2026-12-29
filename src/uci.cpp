

#include <iostream>
#include <algorithm>
#include <cmath>
#include "uci.h"
#include "useful.h"
#include "move.h"
#include "search.h"
#include "evaluation_classic.h"
#include "perft.h"
#include "bench.h"
#include "see.h"
#include "timeman.h"
#ifdef SF_STUDY
#include "sf_adapter.h"
static constexpr int max_uci_threads = 1;
#else
static constexpr int max_uci_threads = 1024;
#endif

#ifdef SF_OB
static constexpr std::string_view engine_suffix = " SF19 hybrid";
#else
static constexpr std::string_view engine_suffix = "";
#endif

void UCI::initialize_uci() const {
    engine->resize_tt(DEFAULT_TT_SIZE);

    engine->initialize_lmr_reductions();

    engine->thread_states.emplace_back();

    Position& position = engine->thread_states[0].position;
    position.set_fen(START_FEN.data());

#ifdef SF_STUDY
    if (engine->study_stockfish) sf_preload();
#endif
}


void UCI::parse_position() {
    if (tokens.size() < 2) return;

    Position& position = engine->thread_states[0].position;

    int next_idx;
    engine->thread_states[0].game_ply = 0;

    FenInfo fen_info;

    if (tokens[1] == "startpos") {
        fen_info = position.set_fen(START_FEN.data());
        next_idx = 2;
    }

    else if (tokens[1] == "dfrc") {
        if (!position.fischer_random_chess) {
            std::cout << "Fischer Random Chess not enabled" << std::endl;
            return;
        }

        fen_info = position.set_fen(START_FEN.data());

        int dfrc_index = std::stoi(tokens[2]);
        position.set_dfrc(dfrc_index);
        next_idx = 3;

        std::cout << position << std::endl;
    }

    else if (tokens[1] == "fen") {
        std::string fen;
        for (int i = 2; i < 8; i++) {
            fen += tokens[i];
            fen += " ";
        }

        fen_info = position.set_fen(fen);
        next_idx = 8;
    }

    else return;

    engine->thread_states[0].fifty_move = fen_info.fifty_move_counter;
    auto& state = engine->thread_states[0];
    state.base_full_moves = fen_info.full_move_counter;
    state.repetition_table[0] = position.repetition_key();

    if (static_cast<int>(tokens.size()) <= next_idx || tokens[next_idx] != "moves") return;

    for (int i = next_idx + 1; i < static_cast<int>(tokens.size()); i++) {
        Move move = Move(position, tokens[i]);
        last_move = move;

        position.set_state(position.state_stack[0], state.fifty_move);
        if (!position.make_move(move, position.state_stack[0], state.fifty_move)) {
            position.undo_move(move, position.state_stack[0], state.fifty_move);
            return;
        }
        position.update_nnue(position.state_stack[0]);

        state.repetition_table[++state.game_ply] = position.repetition_key();
    }
}


void UCI::stop_search() {
    engine->stopped = true;
    for (auto& worker : search_threads)
        if (worker.joinable()) worker.join();
    search_threads.clear();
}


void UCI::parse_go() {
    stop_search();

    Position& position = engine->thread_states[0].position;

    engine->hard_node_limit = engine->soft_node_limit = 0;
    engine->max_depth = MAX_AB_DEPTH - 1;
    Ply d = 0, perft_depth = 0;
    double wtime = 0, btime = 0, winc = 0, binc = 0, movetime = 0;
    long movestogo = 0;
    bool infinite = false;

    for (int i = 1; i < static_cast<int>(tokens.size()); i += 2) {
        std::string type = tokens[i];

        uint64_t value = 0;

        if (static_cast<int>(tokens.size()) > i + 1) value = std::stoi(tokens[i + 1]);

        if (type == "depth") d = static_cast<Ply>(value);

        else if (type == "perft") perft_depth = static_cast<Ply>(value);

        else if (type == "nodes") {
            engine->hard_node_limit = value;
            engine->soft_node_limit = value;
        }

        else if (type == "movetime") movetime = static_cast<double>(value);

        else if (type == "wtime") wtime = static_cast<double>(value);
        else if (type == "btime") btime = static_cast<double>(value);

        else if (type == "winc") winc = static_cast<double>(value);
        else if (type == "binc") binc = static_cast<double>(value);

        else if (type == "movestogo") movestogo = static_cast<long>(value);
        else if (type == "infinite") infinite = true;

    }

    if (perft_depth > 0) {
        Perft perft{};
        uci_perft(perft,position, perft_depth, 0);
        return;
    }
    if (infinite || (d && tokens.size() == 3)) {
        engine->hard_time_limit = TIME_INF;
        engine->soft_time_limit = TIME_INF;
    }
    else {
        double self_time = (position.side == 0) ? wtime : btime;
        double inc = (position.side == 0) ? winc : binc;

        time_handler(*engine, std::max<double>(self_time, 0.0), inc, movetime, movestogo);
    }

    if (d) engine->max_depth = d;

    // Reset before launch so a queued stop or quit cannot be lost at startup.
    engine->reset();
    engine->stopped = false;
    search_threads.emplace_back(search_prepared, std::ref(*engine));
}


void UCI::uci_loop() {

    std::cout << ENGINE_NAME << ' ' << ENGINE_VERSION << engine_suffix << " by " << ENGINE_AUTHOR << std::endl;
    while (getline(std::cin, msg)) {
        tokens.clear();

        tokens = split(msg, ' ');

        if (tokens.empty()) continue;
        if (tokens[0] == "quit") break;

        if (tokens[0] == "stop") {
            stop_search();
        }

        else if (msg == "uci") {
            std::cout << "id name " << ENGINE_NAME << ' ' << ENGINE_VERSION << engine_suffix << std::endl;
            std::cout << "id author Alexander Tian" << std::endl;

            std::cout << "option name Hash type spin default " << DEFAULT_TT_SIZE << " min " << 1 << " max " << 24576
                      << std::endl;

            std::cout << "option name Threads type spin default " << 1 << " min " << 1 << " max " << max_uci_threads
                      << std::endl;

#ifndef SF_OB
            std::cout << "option name UCI_Chess960 type check default false"
                      << std::endl;
#endif

            std::cout << "option name UCI_ShowWDL type check default false"
                      << std::endl;

#ifdef SF_STUDY
            std::cout << "option name StudyEval type combo default "
                      << (DEFAULT_STUDY_STOCKFISH ? "Stockfish" : "Ceres")
                      << " var Ceres var Stockfish\n"
                      << "option name StudyScale type spin default 1000 min 1 max 3000" << std::endl;
#else
            std::cout << "option name UseNNUE type check default true" << std::endl;
#endif

            std::cout << "option name MultiPV type spin default " << 1 << " min " << 1 << " max " << 256
                      << std::endl;

            std::cout << "option name Move Overhead type spin default " << 50 << " min " << 0 << " max " << 1000
                      << std::endl;

#ifdef DO_SEARCH_TUNING
            for (auto& param : search_params.all_parameters) {
                std::cout << "option name " << param->name
                          << " type spin default " << param->v
                          << " min " << param->min
                          << " max " << param->max
                          << std::endl;

            }
#endif
#ifdef SF_OB
            std::cout << "info string NNUE Stockfish 19 1A298AA5 (nn-1a298aa575a0.nnue)" << std::endl;
#elif defined(ALTAIR_NETWORK_ID)
            std::cout << "info string NNUE " ALTAIR_NETWORK_ID << std::endl;
#else
            std::cout << "info string NNUE bundled Ceres" << std::endl;
#endif
            std::cout << "uciok" << std::endl;
        }

        else if (tokens[0] == "setoption" && tokens.size() >= 5) {
            stop_search();
            if (tokens[2] == "Hash") {
                int mb = std::stoi(tokens[4]);
                mb = std::clamp<int>(mb, 1, 32768);

                engine->resize_tt(mb);
                std::cout << engine->transposition_table.size() << " number of hash entries initialized" << std::endl;
            }

            else if (tokens[2] == "Threads") {
                engine->num_threads = std::clamp(std::stoi(tokens[4]), 1, max_uci_threads);
                engine->thread_states.resize(engine->num_threads);
                if (engine->num_threads > 1) engine->clear_tt();
                // A vector relocation can invalidate the position's accumulator pointer.
                engine->thread_states[0].position.ensure_stable();
            }

#ifndef SF_OB
            else if (tokens[2] == "UCI_Chess960") {
                engine->thread_states[0].position.fischer_random_chess = tokens[4] == "true";
            }
#endif

            else if (tokens[2] == "UCI_ShowWDL") {
                engine->show_wdl = tokens[4] == "true";
            }

#ifdef SF_STUDY
            else if (tokens[2] == "StudyEval") {
                if (tokens[4] != "Ceres" && tokens[4] != "Stockfish") {
                    std::cout << "info string Invalid StudyEval" << std::endl;
                    continue;
                }
                const bool enabled = tokens[4] == "Stockfish";
                if (enabled != engine->study_stockfish) engine->clear_tt();
                if (enabled) sf_preload();
                engine->study_stockfish = enabled;
            }

            else if (tokens[2] == "StudyScale") {
                const int scale = std::clamp(std::stoi(tokens[4]), 1, 3000);
                if (scale != engine->study_scale) engine->clear_tt();
                engine->study_scale = scale;
            }
#else
            else if (tokens[2] == "UseNNUE") {
                const bool enabled = tokens[4] == "true";
                if (enabled != engine->use_nnue) engine->clear_tt();
                engine->use_nnue = enabled;
            }
#endif

            else if (tokens[2] == "MultiPV") {
                engine->multi_pv = std::clamp(std::stoi(tokens[4]), 1, 256);
            }

            else if (tokens[2] == "Move" && tokens[3] == "Overhead") {
                engine->move_overhead = std::stoi(tokens[5]);
            }

            else {
#ifdef DO_SEARCH_TUNING
                bool param_changed = false;
                for (auto& param : search_params.all_parameters) {
                    if (tokens[2] == param->name) {
                        param->v = std::stoi(tokens[4]);
                        param_changed = true;
                    }
                }

                if (param_changed) {
                    engine->initialize_lmr_reductions();
                }
#endif
            }
        }

        else if (msg == "isready") {
            std::cout << "readyok" << std::endl;
        }

        else if (msg == "ucinewgame") {
            stop_search();
            Position& position = engine->thread_states[0].position;
            position.set_fen(START_FEN.data());
            engine->new_game();
        }

        else if (tokens[0] == "position") {
            stop_search();
            parse_position();
        }

        else if (tokens[0] == "go") {
            parse_go();
        }

        else if (tokens[0] == "bench") {
            stop_search();
#ifdef SF_OB
            run_bench(*engine, 11);
#else
            run_bench(*engine, BENCH_DEPTH);
#endif
        }

        else if (tokens[0] == "stats") {
            stop_search();

#ifdef SHOW_STATISTICS
            print_statistics(engine->search_results);
#endif
        }

        else if (tokens[0] == "search_tune_config") {
#ifdef DO_SEARCH_TUNING
            print_search_tuning_config();
#endif
        }

#ifdef SF_STUDY
        else if (tokens[0] == "studyprobe") {
            stop_search();
            const auto& state = engine->thread_states[0];
            const Position& position = state.position;
            if (position.is_attacked(position.get_king_pos(position.side), position.side)) {
                std::cout << "info string studyprobe check" << std::endl;
                continue;
            }
            const auto result = sf_evaluate(position, state.fifty_move, false);
            const Score ceres = position.nnue_state.evaluate(position, position.side);
            std::cout << "info string studyprobe psqt " << result.psqt
                      << " positional " << result.positional
                      << " raw " << result.raw << " final " << result.score
                      << " ceres " << ceres << std::endl;
        }
#endif

        else if (tokens[0] == "evaluate") {
            stop_search();
            Score evaluation = engine->evaluate(0);
            std::cout << evaluation << std::endl;
        }

        else if (tokens[0] == "see") {
            stop_search();
            Position& position = engine->thread_states[0].position;
            std::cout << get_static_exchange_evaluation(position, Move(position, tokens[1]), 1) << std::endl;
        }

        else if (tokens[0] == "fen") {
            stop_search();
            Position& position = engine->thread_states[0].position;
            const auto& state = engine->thread_states[0];
            const int full_move = state.base_full_moves + (state.game_ply + (position.side == WHITE)) / 2;
            std::cout << position.get_fen(state.fifty_move) << ' ' << full_move << std::endl;
        }
    }
    stop_search();
}
