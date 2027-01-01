from collections import OrderedDict
from test.test_json import PyTest, CTest
from test.support import bigaddrspacetest


# str subclass which returns a different string on str(obj)
class StrSubclass(str):
    def __str__(self):
        return "StrSubclass"

CASES = [
    ('/\\"\ucafe\ubabe\uab98\ufcde\ubcda\uef4a\x08\x0c\n\r\t`1~!@#$%^&*()_+-=[]{}|;:\',./<>?', '"/\\\\\\"\\ucafe\\ubabe\\uab98\\ufcde\\ubcda\\uef4a\\b\\f\\n\\r\\t`1~!@#$%^&*()_+-=[]{}|;:\',./<>?"'),
    ('\u0123\u4567\u89ab\ucdef\uabcd\uef4a', '"\\u0123\\u4567\\u89ab\\ucdef\\uabcd\\uef4a"'),
    ('controls', '"controls"'),
    ('\x08\x0c\n\r\t', '"\\b\\f\\n\\r\\t"'),
    ('\x00\x1f\x7f', '"\\u0000\\u001f\\u007f"'),
    ('{"object with 1 member":["array with 1 element"]}', '"{\\"object with 1 member\\":[\\"array with 1 element\\"]}"'),
    (' s p a c e d ', '" s p a c e d "'),
    ('\U0001d120', '"\\ud834\\udd20"'),
    ('\u03b1\u03a9', '"\\u03b1\\u03a9"'),
    ("`1~!@#$%^&*()_+-={':[,]}|;.</>?", '"`1~!@#$%^&*()_+-={\':[,]}|;.</>?"'),
    # Don't call obj.__str__() on str subclasses
    (StrSubclass('ascii'), '"ascii"'),
]

class TestEncodeBasestringAscii:
    def test_encode_basestring_ascii(self):
        fname = self.json.encoder.encode_basestring_ascii.__name__
        for input_string, expect in CASES:
            result = self.json.encoder.encode_basestring_ascii(input_string)
            self.assertEqual(result, expect,
                f'{result!r} != {expect!r} for {fname}({input_string!r})')

    def test_lengths(self):
        # The C encoder reads several bytes at a time and reserves the output
        # for 256 bytes of the input.
        encoder = self.json.encoder
        escapes = {
            'a': 'a', '"': '\\"', '\0': '\\u0000', '\x7f': '\\u007f',
            '\xe9': '\\u00e9', '\u3042': '\\u3042', '\udc80': '\\udc80',
            '\U0001f40d': '\\ud83d\\udc0d',
        }
        for a in escapes:
            chunk = 256 // len(a.encode('utf-8', 'surrogatepass'))
            for b in escapes:
                for n in *range(20), *range(chunk - 2, chunk + 3):
                    text = a * n + b + a * n
                    with self.subTest(text=text):
                        a2, b2 = escapes[a], escapes[b]
                        self.assertEqual(encoder.encode_basestring_ascii(text),
                                         f'"{a2 * n}{b2}{a2 * n}"')
                        a2, b2 = (escapes[c] if c in '"\0' else c
                                  for c in (a, b))
                        self.assertEqual(encoder.encode_basestring(text),
                                         f'"{a2 * n}{b2}{a2 * n}"')

    def test_ordered_dict(self):
        # See issue 6105
        items = [('one', 1), ('two', 2), ('three', 3), ('four', 4), ('five', 5)]
        s = self.dumps(OrderedDict(items))
        self.assertEqual(s, '{"one": 1, "two": 2, "three": 3, "four": 4, "five": 5}')

    def test_sorted_dict(self):
        items = [('one', 1), ('two', 2), ('three', 3), ('four', 4), ('five', 5)]
        s = self.dumps(dict(items), sort_keys=True)
        self.assertEqual(s, '{"five": 5, "four": 4, "one": 1, "three": 3, "two": 2}')


class TestPyEncodeBasestringAscii(TestEncodeBasestringAscii, PyTest): pass
class TestCEncodeBasestringAscii(TestEncodeBasestringAscii, CTest):
    @bigaddrspacetest
    def test_overflow(self):
        size = (2**32)//6 + 1
        s = "\x00"*size
        with self.assertRaises(OverflowError):
            self.json.encoder.encode_basestring_ascii(s)
