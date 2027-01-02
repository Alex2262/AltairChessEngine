"""Compile the actual platform-independent head loader with synthetic Quad512 inputs."""

from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


FIXTURES = r"""
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>

#define ALTAIR_QUAD_WIDTH 512
constexpr size_t FEATURE_WIDTH = 512;
constexpr size_t LAYER1_SIZE = 1024;
constexpr size_t MATERIAL_OUTPUT_BUCKETS = 1;
constexpr int QA = 255, CRELU_MIN = 0;

struct NNUE_Params {
    std::array<int16_t, 768 * FEATURE_WIDTH> feature_weights{};
    std::array<int16_t, FEATURE_WIDTH> feature_bias{};
    std::array<int16_t, 4 * FEATURE_WIDTH> output_weights{};
    std::array<int16_t, 1> output_bias{};
};

LOADER

void expect_word(NNUE_Params& params) {
    const NNUE_Params original = params;
    Head8 head;
    head.load(params);
    assert(!head.valid && !head.signed_groups);
    assert(params.feature_weights == original.feature_weights);
    assert(params.feature_bias == original.feature_bias);
    assert(params.output_weights == original.output_weights);
    assert(params.output_bias == original.output_bias);
}

int main() {
    static NNUE_Params params;
    params.feature_weights[4] = 7;
    params.feature_bias[4] = 10;
    params.output_weights[4] = -128;
    params.output_bias[0] = 190;
    Head8 plain;
    plain.load(params);
    assert(plain.valid && !plain.signed_groups && plain.data[4] == -128);
    assert(params.feature_weights[4] == 7 && params.feature_bias[4] == 10);

    params.output_weights = {};
    params.output_weights[3] = -128;                          // mover exception
    params.output_weights[2 * FEATURE_WIDTH + 17] = 128;      // opponent exception
    params.output_weights[9] = 128;                          // common mover extreme
    params.output_weights[3 * FEATURE_WIDTH + 9] = -128;     // common opponent extreme
    for (size_t head = 0; head < 4; ++head) {
        const auto offset = head * FEATURE_WIDTH;
        params.output_weights[offset + 1] = 11 + head;      // padding lane in first group
        params.output_weights[offset + 5] = -4;
        params.output_weights[offset + 100] = 13 + head;    // common group
        params.output_weights[offset + 110] = -3;
    }

    std::array<size_t, FEATURE_WIDTH> first, second;
    assert(signed_channel_order(params, first) && signed_channel_order(params, second));
    assert(first == second);
    const std::array<size_t, 16> prefix{3, 17, 0, 1, 2, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15};
    assert(std::equal(prefix.begin(), prefix.end(), first.begin()));
    assert(first[16] == 9);
    auto sorted = first;
    std::sort(sorted.begin(), sorted.end());
    for (size_t i = 0; i < FEATURE_WIDTH; ++i) assert(sorted[i] == i);

    const auto original = params;
    Head8 signed_head;
    signed_head.load(params);
    assert(signed_head.valid && signed_head.signed_groups);
    assert(signed_head.data[0] == -128 && signed_head.data[2 * FEATURE_WIDTH + 1] == -128);
    assert(signed_head.data[16] == -128 && signed_head.data[3 * FEATURE_WIDTH + 16] == -128);
    assert(params.output_bias == original.output_bias);
    for (size_t i = 0; i < FEATURE_WIDTH; ++i) {
        assert(params.feature_bias[i] == original.feature_bias[first[i]]);
        for (size_t row = 0; row < 768; ++row)
            assert(params.feature_weights[row * FEATURE_WIDTH + i] ==
                   original.feature_weights[row * FEATURE_WIDTH + first[i]]);
    }
    for (size_t head = 0; head < 4; ++head) {
        int64_t packed_dot[2]{}, word_dot[2]{};
        for (size_t i = 0; i < FEATURE_WIDTH; ++i) {
            const int activation = std::clamp(static_cast<int>(first[i]) + 60, 0, 255);
            const bool exceptional = i < 16;
            const size_t group = exceptional ? 0 : 1;
            const int signed_code = signed_head.data[head * FEATURE_WIDTH + i];
            assert(params.output_weights[head * FEATURE_WIDTH + i] ==
                   original.output_weights[head * FEATURE_WIDTH + first[i]]);
            packed_dot[group] += activation * activation * signed_code;
            word_dot[group] += activation * activation * original.output_weights[head * FEATURE_WIDTH + first[i]];
        }
        for (size_t group = 0; group < 2; ++group) {
            assert(packed_dot[group] != 0 && word_dot[group] != 0);
            const bool reversed = (head < 2) != (group == 0);
            assert((reversed ? -packed_dot[group] : packed_dot[group]) == word_dot[group]);
        }
        const int64_t corrected = head < 2 ? packed_dot[0] - packed_dot[1] : packed_dot[1] - packed_dot[0];
        assert(corrected == word_dot[0] + word_dot[1]);
    }

    params = original;
    params.output_weights[2 * FEATURE_WIDTH + 3] = -128;    // opposite requirements at one channel
    expect_word(params);
    params = original;
    params.output_weights[20] = 129;                        // exceeds either byte polarity
    expect_word(params);
    params = original;
    std::fill_n(params.output_weights.begin() + 25, 16, -128); // more than 16 exceptions
    expect_word(params);
    params.output_weights = {};
    std::fill(params.output_weights.begin(), params.output_weights.begin() + FEATURE_WIDTH, 128);
    params.output_weights[3] = -128;
    expect_word(params);                                   // insufficient nonextreme padding

    params.output_weights = {};
    std::fill_n(params.output_weights.begin() + 25, 16, -128);
    params.output_weights[2 * FEATURE_WIDTH + 25] = 128;
    assert(signed_channel_order(params, first));
    for (size_t i = 0; i < 16; ++i) assert(first[i] == i + 25);
    Head8 full_group;
    full_group.load(params);
    assert(full_group.valid && full_group.signed_groups);
}
"""


def main():
    path = Path(__file__).resolve().parents[1] / "src/nnue.cpp"
    source = path.read_text()
    loader = source.split("#ifdef __ARM_FEATURE_MATMUL_INT8\nnamespace {\n", 1)[1]
    loader = loader.split("} // namespace\n#endif\n\n// Raw files", 1)[0]
    with TemporaryDirectory(prefix="altair-signed-head-") as temporary:
        fixture = Path(temporary) / "test.cpp"
        fixture.write_text(FIXTURES.replace("LOADER", loader))
        binary = fixture.with_suffix("")
        subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-pedantic", str(fixture),
                        "-o", str(binary)], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
