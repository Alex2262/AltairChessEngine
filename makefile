# Altair search with the Stockfish 19 evaluator. See SF19.md.
CXX := clang++
EXE ?= AltairSF19
SF := vendor/stockfish/src
OUT := build/$(notdir $(EXE))-sf19
COMMON := -std=c++20 -O2 -ffunction-sections -fdata-sections -DNDEBUG -pthread -MMD -MP
TARGET := $(EXE)
ifeq ($(OS),Windows_NT)
    # OpenBench supplies a basename without .exe and may invoke native GNU make.
    TARGET := $(if $(filter %.exe,$(EXE)),$(EXE),$(EXE).exe)
    # A Windows clang++ may default to the MSVC ABI, which disables
    # incbin in Stockfish. Use the MinGW toolchain for that case.
    ifneq (,$(findstring msvc,$(shell $(CXX) -dumpmachine)))
        override CXX := g++
    endif
    PYTHON ?= python
    POSITION_FLAGS := -I$(OUT)
    ARCH := x86_64
    COMMON += -DNOMINMAX
    LDLIBS += -static -Wl,--gc-sections,--stack,16777216
    ifneq (,$(findstring clang,$(CXX)))
        LDLIBS += -fuse-ld=lld
    endif
    INCBIN_FLAGS := -DINCBIN_OUTPUT_SECTION=\".rdata\"
else
    ARCH := $(shell uname -m)
    KERNEL := $(shell uname -s)
endif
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
ifeq ($(KERNEL),Linux)
    LDLIBS += -Wl,--gc-sections -latomic -lrt
    ifneq (,$(findstring clang,$(CXX)))
        # Match Altair's Linux clang toolchain and its lld-specific flags.
        LDLIBS += -fuse-ld=lld
        SFLAGS += -fconstexpr-steps=500000000
    endif
endif
ifeq ($(OS),Windows_NT)
    ifneq (,$(findstring clang,$(CXX)))
        SFLAGS += -fconstexpr-steps=500000000
    else
        SFLAGS += -fconstexpr-ops-limit=500000000
    endif
endif
AFLAGS := -DSF_STUDY -DSF_OB -DALTAIR_SRC_DIR=\"src/\"
ifeq ($(KERNEL),Darwin)
    LDLIBS += -Wl,-dead_strip
endif

# Limit the number of compiler processes even under OpenBench's unbounded -j.
# Discard unused functions referring to Stockfish search, UCI and tablebases.
OBJECTS := $(OUT)/altair.o $(OUT)/position.o $(OUT)/network.o
NET := nn-1a298aa575a0.nnue
EVALFILE ?= $(NET)
SHA := 1a298aa575a085434d29027978dc36867fe9c5bcea9376654b7a8eba1e52dfc2

.PHONY: all check-net
all: $(TARGET)
check-net:
ifeq ($(OS),Windows_NT)
	@$(PYTHON) tools/prepare_sf19_net.py "$(EVALFILE)" "$(SHA)" "$(OUT)/$(NET)"
$(OBJECTS): | check-net
$(OUT)/position.o: check-net
else
	@mkdir -p "$(OUT)"
	@python3 -c 'import hashlib,pathlib,sys; data=pathlib.Path(sys.argv[1]).read_bytes(); hashlib.sha256(data).hexdigest()==sys.argv[2] or sys.exit("Wrong Stockfish 19 network"); pathlib.Path(sys.argv[3]).write_bytes(data)' "$(EVALFILE)" "$(SHA)" "$(OUT)/$(NET)"
endif
$(OUT)/altair.o: EXTRA := $(AFLAGS) $(INCBIN_FLAGS) -Wa,-Isrc
$(OUT)/altair.o: src/ceres-net.bin
$(OUT)/position.o: EXTRA := $(AFLAGS) $(SFLAGS) -I$(SF) $(POSITION_FLAGS)
$(OUT)/network.o: EXTRA := $(SFLAGS) $(INCBIN_FLAGS) -Wa,-I$(OUT)
$(OUT)/network.o: check-net
$(OUT)/%.o: unity/%.cpp makefile
ifneq ($(OS),Windows_NT)
	@mkdir -p $(@D)
endif
	$(CXX) $(COMMON) $(EXTRA) -c $< -o $@
$(TARGET): $(OBJECTS)
	$(CXX) -pthread $^ $(LDLIBS) -o "$@"
-include $(OBJECTS:.o=.d)
