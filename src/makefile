# OpenBench Stockfish 19 opponent only. Build the Altair hybrid from the root.
ifeq ($(OS),Windows_NT)
    PYTHON ?= python
else
    PYTHON ?= python3
endif
EXE ?= Stockfish
.PHONY: all
all:
	$(PYTHON) ../tools/build_opponent.py "$(CXX)" "$(EXE)" "$(EVALFILE)"
