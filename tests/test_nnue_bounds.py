"""Check the integer bounds used when embedding Dual and Quad networks."""
from array import array
from pathlib import Path
import runpy
import unittest


prepare = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'tools/build_nnue.py'))['prepare']


def network(positive=0, negative=0, bias=0, stride=773, width=512):
    # Pack each requested magnitude into legal signed head weights.
    words = array('h', [0]) * (stride * width + 1)
    offset = 769 * width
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

    def test_signed_score_bound_includes_bias(self):
        limit = (2**31 - 1) // 400
        for sign, sums in [(1, (21055, 0)), (-1, (0, 21055))]:
            with self.subTest(sign=sign):
                bias = sign * (limit - 21055 * 255)
                data = network(*sums, bias)
                self.assertEqual(prepare(data), ('Quad512', 512, data))
                with self.assertRaisesRegex(ValueError, 'integer bounds'):
                    prepare(network(*sums, bias + sign))

    def test_other_guards(self):
        with self.assertRaisesRegex(ValueError, 'integer bounds'):
            prepare(network(17000, 17000))  # full dot product
        for index, value in [(0, 993), (-2, -129)]:
            data = array('h', [0]) * (773 * 512 + 1)
            data[index] = value
            with self.assertRaisesRegex(ValueError, 'integer bounds'):
                prepare(data.tobytes())

    def test_dual_mixed_signs_and_extremes(self):
        data = network(11520, 11520, stride=771)
        self.assertEqual(prepare(data), ('Dual512', 512, data))
        limit = (2**31 - 1) // 400
        for sign, sums in [(1, (21055, 750)), (-1, (750, 21055))]:
            with self.subTest(sign=sign):
                bias = sign * (limit - 21055 * 255)
                data = network(*sums, bias, stride=771, width=1024)
                self.assertEqual(prepare(data), ('Dual1024', 1024, data))
                with self.assertRaisesRegex(ValueError, 'integer bounds'):
                    prepare(network(*sums, bias + sign, stride=771, width=1024))
        with self.assertRaisesRegex(ValueError, 'integer bounds'):
            prepare(network(17000, 17000, stride=771, width=1024))


if __name__ == '__main__':
    unittest.main()
