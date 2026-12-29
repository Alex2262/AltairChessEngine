#pragma once
class Position;
struct SFResult {
    int psqt, positional, raw, score;
};
SFResult sf_evaluate(const Position&, int fifty_move, bool checked);
void sf_preload();
