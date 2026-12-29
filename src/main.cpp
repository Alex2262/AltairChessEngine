

#include <iostream>
#include <random>
#include "position.h"
#include "perft.h"
#include "uci.h"
#include "bench.h"
#include "datagen.h"

int main(int argc, char* argv[]) {

    UCI main_uci;
    main_uci.initialize_uci();

    // BENCH arg-parsing
    bool bench_flag = false;
    bool datagen_flag = false;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "bench") == 0) bench_flag = true;
        if (strcmp(argv[i], "datagen") == 0) datagen_flag = true;
    }

    if (bench_flag) {
#ifdef SF_OB
        Ply depth = 11;
#else
        Ply depth = BENCH_DEPTH;
#endif
        if (argc >= 3) {
            std::string input_depth = argv[2];
            depth = std::stoi(input_depth);
        }
        run_bench(*main_uci.engine, depth);
        return 0;
    }

    if (datagen_flag) {
#ifdef SF_OB
        std::cerr << "Datagen is unavailable in the SF19 hybrid OpenBench build" << std::endl;
        return 1;
#else
        Datagen datagen{};

        if (argc < 3) {
            std::cout << "Thread number expected" << std::endl;
            return 0;
        }

        std::string thread_count = argv[2];
        std::random_device random_device;
        std::mt19937 gen(random_device());
        std::uniform_int_distribution<> distribution(1, 1048576);

        int thread_num = std::stoi(thread_count);

        datagen.threads = thread_num;
        datagen.random_seed = distribution(gen);

        datagen.start_datagen();

        return 0;
#endif
    }

    // Begin the UCI input loop
    main_uci.uci_loop();


    return 0;
}
