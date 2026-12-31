"""Check the integer bounds used when embedding a Quad network."""
from array import array
from pathlib import Path
import runpy
import unittest


prepare = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'tools/build_nnue.py'))['prepare']


def network(positive=0, negative=0, bias=0, stride=773):
    # Pack each requested magnitude into legal signed head weights.
    words = array('h', [0]) * (stride * 512 + 1)
    offset = 769 * 512
    for sign, total in ((1, positive), (-1, negative)):
        count, remainder = divmod(total, 128)
        values = array('h', [sign * 128]) * count
        if remainder:
            values.append(sign * remainder)
        words[offset:offset + len(values)] = values
        offset += len(values)
    words[-1] = bias
    return words.tobytes()


class IntegerBounds(unittest.TestCase):
    def test_mixed_signs(self):
        # Adding both magnitudes gives 2,350,080,000. Since activations are
        # nonnegative, either extreme has magnitude at most 1,175,040,000.
        data = network(11520, 11520)
        self.assertEqual(prepare(data), ('Quad512', 512, data))

    def test_signed_dot_bound(self):
        limit = (2**31 - 1) // 255**2
        for positive, negative, bias in [(limit, 17000, 32767), (17000, limit, -32768)]:
            with self.subTest(positive=positive, negative=negative):
                data = network(positive, negative, bias)
                self.assertEqual(prepare(data), ('Quad512', 512, data))
                with self.assertRaisesRegex(ValueError, 'integer bounds'):
                    prepare(network(positive + (bias > 0), negative + (bias < 0), bias))

    def test_scaled_score_uses_wide_intermediate(self):
        # Either endpoint can exceed the old int32 bound before division.
        for bias in (32767, -32768):
            with self.subTest(bias=bias):
                data = network(22000, 22000, bias)
                self.assertEqual(prepare(data), ('Quad512', 512, data))

    def test_other_guards(self):
        for index, value in [(0, 993), (-2, -129)]:
            data = array('h', [0]) * (773 * 512 + 1)
            data[index] = value
            with self.assertRaisesRegex(ValueError, 'integer bounds'):
                prepare(data.tobytes())

    def test_dual_check_unchanged(self):
        with self.assertRaisesRegex(ValueError, 'integer bounds'):
            prepare(network(11520, 11520, stride=771))
        with self.assertRaisesRegex(ValueError, 'integer bounds'):
            prepare(network(22000, stride=771))


if __name__ == '__main__':
    unittest.main()
