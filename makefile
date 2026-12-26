
# engine name
EXE      = Altair

SOURCES      := src/evaluation_classic.cpp src/main.cpp src/move.cpp src/perft.cpp src/position.cpp src/search.cpp \
				src/useful.cpp src/uci.cpp src/bench.cpp src/see.cpp src/bitboard.cpp src/move_ordering.cpp \
				src/datagen.cpp src/nnue.cpp src/timeman.cpp

TEST_SOURCES 	   := tests/maxheap_test.cpp
ENGINE_LIB_SOURCES := $(filter-out src/main.cpp, $(SOURCES))

CXXFLAGS     := -O3 -std=c++20 -march=native -Wall -Wextra -pedantic -DNDEBUG -flto -DALTAIR_SRC_DIR=\"src/\"
TEST_CXXFLAGS := -O0 -g -std=c++20 -Wall -Wextra -pedantic

CXX          := clang++
SUFFIX       :=

PGO := true

LLVM_PROF_CMD = llvm-profdata

ifeq ($(native),1)
    CXXFLAGS += -march=native

    ifeq (,$(shell where llvm-profdata))
    	override PGO := off
    endif
endif

# Detect Windows
ifeq ($(OS), Windows_NT)
    SUFFIX   := .exe
    CXXFLAGS += -static
    CXXFLAGS += -fuse-ld=lld
else

    DETECTED_OS := $(shell uname -s)
    ifneq (,$(findstring clang,$(shell $(CXX) --version)))
        ifneq ($(DETECTED_OS), Darwin)
            CXXFLAGS += -fuse-ld=lld

            ifeq (,$(shell which llvm-profdata))
              	override PGO := false
            endif
        else
            LLVM_PROF_CMD = xcrun llvm-profdata
        endif
    else
    	override PGO := false
    endif
	CXXFLAGS += -pthread

endif

OUT := $(EXE)$(SUFFIX)
TEST_OUT := tests/heap_test$(SUFFIX)
BUILD := build/$(notdir $(OUT))
OBJECTS := $(patsubst src/%.cpp,$(BUILD)/%.o,$(SOURCES))
LIB_OBJECTS := $(filter-out $(BUILD)/main.o,$(OBJECTS))

# The same revision can be built with two different networks by OpenBench.
# Rebuild all translation units together, even when reusing the output name.
.PHONY: make pgo prepare selfplay
make: $(OBJECTS)
	$(CXX) $(CXXFLAGS) -o "$(OUT)" $^

$(BUILD)/%.o: src/%.cpp prepare
	$(CXX) $(filter-out -fuse-ld=lld -static,$(CXXFLAGS)) -c $< -o $@

ifneq ($(origin EVALFILE),undefined)
    export EVALFILE
    PYTHON ?= $(if $(filter Windows_NT,$(OS)),python,python3)
    CXXFLAGS += -include $(BUILD)/network.h
    PACK_NET = $(PYTHON) tools/build_nnue.py "$(BUILD)"
endif

prepare:
	mkdir -p "$(BUILD)"
	$(PACK_NET)

SELFPLAY_EXE ?= selfplay
selfplay: $(LIB_OBJECTS)
	$(CXX) $(CXXFLAGS) -Isrc -o "$(SELFPLAY_EXE)$(SUFFIX)" tools/selfplay.cpp $^

pgo: prepare
ifeq ($(PGO), true)
	$(CXX) $(CXXFLAGS) -fprofile-instr-generate -o $(OUT) $(SOURCES)

ifeq ($(OS), Windows_NT)
	$(OUT) bench 20
else
	./$(OUT) bench 20
endif

	$(LLVM_PROF_CMD) merge -output="Altair.profdata" *.profraw
	$(CXX) $(CXXFLAGS) -o $(OUT) $(SOURCES) -fprofile-instr-use="Altair.profdata"
	rm "Altair.profdata"
	rm *.profraw

else
	$(CXX) $(CXXFLAGS) -o $(OUT) $(SOURCES)
endif

tests: $(TEST_OUT)
$(TEST_OUT): prepare
	$(CXX) $(filter-out -flto -DNDEBUG,$(CXXFLAGS)) $(TEST_CXXFLAGS) -o $(TEST_OUT) $(TEST_SOURCES) $(ENGINE_LIB_SOURCES)

test: $(TEST_OUT)
	./$(TEST_OUT)

.PHONY: test-positions
test-positions: prepare
	$(CXX) $(filter-out -flto -DNDEBUG,$(CXXFLAGS)) -Isrc tests/dfrc_test.cpp \
		src/position.cpp src/move.cpp src/bitboard.cpp src/useful.cpp src/nnue.cpp -o $(EXE)-dfrc-test$(SUFFIX)
	"$(abspath $(EXE)-dfrc-test$(SUFFIX))"
	$(CXX) $(filter-out -flto -DNDEBUG,$(CXXFLAGS)) -Isrc tests/repetition_test.cpp \
		$(ENGINE_LIB_SOURCES) -o $(EXE)-repetition-test$(SUFFIX)
	"$(abspath $(EXE)-repetition-test$(SUFFIX))"

clean:
	rm -f $(OBJECTS) $(BUILD)/net.bin $(BUILD)/network.h *.o

