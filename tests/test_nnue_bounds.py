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
        # Adding both magnitudes gives 2,340,900,000. Since activations are
        # nonnegative, either extreme has magnitude at most 1,170,450,000.
        data = network(18000, 18000)
        self.assertEqual(prepare(data), ('Quad512', 512, data))

    def test_maximum_signed_quad_dot_products(self):
        limit = 4 * 512 * 128
        for positive, negative, bias in [(limit, 0, 32767), (0, limit, -32768)]:
            with self.subTest(positive=positive, negative=negative):
                data = network(positive, negative, bias)
                self.assertEqual(prepare(data), ('Quad512', 512, data))

    def test_other_guards(self):
        for index, value in [(0, 993), (768 * 512, -993), (-2, -129), (-2, 129)]:
            data = array('h', [0]) * (773 * 512 + 1)
            data[index] = value
            with self.assertRaisesRegex(ValueError, 'integer bounds'):
                prepare(data.tobytes())

    def test_dual_check_unchanged(self):
        bias = 32767
        limit = ((2**31 - 1) // 400 - bias) // 255
        data = network(limit, bias=bias, stride=771)
        self.assertEqual(prepare(data), ('Dual512', 512, data))
        with self.assertRaisesRegex(ValueError, 'integer bounds'):
            prepare(network(limit + 1, bias=bias, stride=771))
        with self.assertRaisesRegex(ValueError, 'integer bounds'):
            prepare(network(11520, 11520, stride=771))
        with self.assertRaisesRegex(ValueError, 'integer bounds'):
            prepare(network(4 * 512 * 128 // 2, stride=771))


if __name__ == '__main__':
    unittest.main()
