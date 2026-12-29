# Altair search with the Stockfish 19 evaluator. See SF19.md.
CXX := clang++
EXE ?= AltairSF19
SF := vendor/stockfish/src
OUT := build/$(notdir $(EXE))-sf19
COMMON := -std=c++20 -O3 -DNDEBUG -pthread -MMD -MP
ARCH := $(shell uname -m)
SFLAGS := -DIS_64BIT -DUSE_POPCNT
ifeq ($(ARCH),x86_64)
    COMMON += -march=x86-64-v3
    SFLAGS += -DUSE_AVX2 -DUSE_SSE41 -DUSE_SSSE3 -DUSE_SSE2
else ifneq ($(filter arm64 aarch64,$(ARCH)),)
    COMMON += -march=native
    SFLAGS += -DUSE_NEON=8 -DUSE_NEON_DOTPROD
else
    $(error Requires x86-64-v3 or ARM64 with dot product)
endif
ifeq ($(shell uname -s),Linux)
    LDLIBS += -latomic -lrt
    ifneq (,$(findstring clang,$(CXX)))
        SFLAGS += -fconstexpr-steps=500000000
    endif
endif
AFLAGS := -DSF_STUDY -DSF_OB -DALTAIR_SRC_DIR=\"src/\"
SSRC := $(filter-out $(SF)/main.cpp,$(wildcard $(SF)/*.cpp $(SF)/nnue/*.cpp $(SF)/nnue/features/*.cpp $(SF)/syzygy/*.cpp))
SOBJ := $(patsubst $(SF)/%.cpp,$(OUT)/sf/%.o,$(SSRC))
AOBJ := $(patsubst src/%.cpp,$(OUT)/alt/%.o,$(wildcard src/*.cpp))
NET := nn-1a298aa575a0.nnue
EVALFILE ?= $(NET)
SHA := 1a298aa575a085434d29027978dc36867fe9c5bcea9376654b7a8eba1e52dfc2

.PHONY: all check-net
all: $(EXE)
check-net:
	@mkdir -p "$(OUT)"
	@python3 -c 'import hashlib,pathlib,sys; data=pathlib.Path(sys.argv[1]).read_bytes(); hashlib.sha256(data).hexdigest()==sys.argv[2] or sys.exit("Wrong Stockfish 19 network"); pathlib.Path(sys.argv[3]).write_bytes(data)' "$(EVALFILE)" "$(SHA)" "$(OUT)/$(NET)"
$(OUT)/sf/%.o: $(SF)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(COMMON) $(SFLAGS) -Wa,-I$(OUT) -c $< -o $@
$(OUT)/sf/nnue/network.o: check-net
$(OUT)/alt/%.o: src/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(COMMON) $(AFLAGS) -Wa,-Isrc -c $< -o $@
$(OUT)/alt/nnue.o: src/ceres-net.bin
$(OUT)/alt/sf_adapter.o: AFLAGS += $(SFLAGS) -I$(SF)
$(EXE): $(AOBJ) $(SOBJ)
	$(CXX) -pthread $^ $(LDLIBS) -o "$@"
-include $(SOBJ:.o=.d) $(AOBJ:.o=.d)
