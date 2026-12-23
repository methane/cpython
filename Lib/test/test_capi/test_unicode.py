import signal
import sys
import textwrap
import unittest
from test import support
from test.support import import_helper
from test.support import threading_helper
from test.support.script_helper import assert_python_failure, assert_python_ok
from threading import Thread

try:
    import ctypes
except ImportError:
    ctypes = None

# Skip the test if one these modules is not available
_testcapi = import_helper.import_module('_testcapi')
_testlimitedcapi = import_helper.import_module('_testlimitedcapi')
_testinternalcapi = import_helper.import_module('_testinternalcapi')
from _testcapi import PY_SSIZE_T_MIN, PY_SSIZE_T_MAX, SIZEOF_WCHAR_T


MAX_UNICODE = _testinternalcapi._Py_MAX_UNICODE
# The first invalid character after MAX_UNICODE
INVALID_CHAR = MAX_UNICODE + 1
# Maximum invalid character which fits into 32-bit Py_UCS4
MAX_INVALID_CHAR = 0xFFFF_FFFF
NULL = None
USED_STR_ERROR = 'Cannot modify a string currently used'

class Str(str):
    pass

class StrLike:
    def __init__(self, value):
        self.value = value
    def __str__(self):
        return self.value


PyUnicode_1BYTE_KIND = 1
PyUnicode_2BYTE_KIND = 2
PyUnicode_4BYTE_KIND = 4

SSTATE_NOT_INTERNED = 0
SSTATE_INTERNED_MORTAL = 1
SSTATE_INTERNED_IMMORTAL = 2
SSTATE_INTERNED_IMMORTAL_STATIC = 3


def make_fsr(text):
    # Exercise the legacy writable-buffer API, independently of constructors
    # that now encode their fixed-width input into UTF-8 primary storage.
    if not text:
        return ''
    value, copied = _testcapi.unicode_copycharacters(
        text, 0, text, 0, len(text))
    assert copied == len(text)
    return value


def assert_invalid_string(testcase, text):
    # Check that a Unicode string contains invalid characters:
    # not in range [U+0000; U+10ffff]
    testcase.assertRaises(SystemError, list, text)


@unittest.skipIf(_testcapi is None, 'need _testcapi module')
class UnicodeRepresentationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.UCS1 = _testcapi._PyUnicode_FORMAT_UCS1
        cls.UCS2 = _testcapi._PyUnicode_FORMAT_UCS2
        cls.UCS4 = _testcapi._PyUnicode_FORMAT_UCS4
        cls.UTF8 = _testcapi._PyUnicode_FORMAT_UTF8
        cls.FSR = cls.UCS1 | cls.UCS2 | cls.UCS4
        cls.ALL = cls.FSR | cls.UTF8

    @staticmethod
    def make_string(text):
        return text.encode('utf-8', 'surrogatepass').decode('utf-8', 'surrogatepass')

    def check_view(self, view, text, format, *, borrowed=True):
        if format == self.UTF8:
            data = text.encode('utf-8', 'surrogatepass')
            itemsize, buffer_format = 1, 'B'
        else:
            itemsize, buffer_format = {
                self.UCS1: (1, 'B'), self.UCS2: (2, '=H'), self.UCS4: (4, '=I'),
            }[format]
            data = b''.join(ord(ch).to_bytes(itemsize, sys.byteorder) for ch in text)
        self.assertEqual(_testcapi.unicode_view_info(view),
                         (format, data, itemsize, buffer_format, 1, 1, borrowed))

    def test_export_utf8(self):
        for text in ('', 'ascii', 'é', 'café', '日本語', 'a😀b',
                     'x\0é', 'a\ud800\udcffb', '\ud800\udc00'):
            for factory in (self.make_string, Str):
                with self.subTest(text=ascii(text), factory=factory):
                    value = factory(text)
                    before = _testcapi.unicode_storage(value)
                    view = _testcapi.unicode_export(value, self.ALL)
                    self.check_view(view, text, self.UTF8)
                    _testcapi.unicode_view_release(view)
                    self.assertEqual(_testcapi.unicode_storage(value), before)
                    if not before[3]:
                        with self.assertRaises(BufferError):
                            _testcapi.unicode_export(value, self.FSR)
                        self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_export_ascii_as_ucs1(self):
        for factory in (self.make_string, Str):
            value = factory('a\0b')
            view = _testcapi.unicode_export(value, self.FSR)
            self.check_view(view, value, self.UCS1)
            _testcapi.unicode_view_release(view)

    def test_export_fsr_and_utf8_cache(self):
        for ch, kind in ((0xe9, self.UCS1), (0x100, self.UCS2),
                         (0xd800, self.UCS2), (0x10000, self.UCS4)):
            for cache in ('hash', 'strict'):
                if cache == 'strict' and ch == 0xd800:
                    continue
                with self.subTest(ch=ch, cache=cache):
                    text = chr(ch) * 3
                    value = _testcapi.unicode_new(3, ch)
                    before = _testcapi.unicode_storage(value)
                    self.assertEqual(before[4], 0)
                    view = _testcapi.unicode_export(value, self.ALL)
                    self.check_view(view, text, kind)
                    _testcapi.unicode_view_release(view)
                    with self.assertRaises(BufferError):
                        _testcapi.unicode_export(value, self.UTF8)
                    other = self.UCS4 if kind != self.UCS4 else self.UCS1
                    with self.assertRaises(BufferError):
                        _testcapi.unicode_export(value, other)
                    self.assertEqual(_testcapi.unicode_storage(value), before)

                    if cache == 'hash':
                        hash(value)
                    else:
                        _testcapi.unicode_asutf8(value, 0)
                    before = _testcapi.unicode_storage(value)
                    view = _testcapi.unicode_export(value, self.ALL)
                    self.check_view(view, text, self.UTF8)
                    _testcapi.unicode_view_release(view)
                    view = _testcapi.unicode_export(value, self.FSR)
                    self.check_view(view, text, kind)
                    _testcapi.unicode_view_release(view)
                    self.assertEqual(_testcapi.unicode_storage(value), before)
                    if ch == 0xd800:
                        with self.assertRaises(UnicodeEncodeError):
                            _testcapi.unicode_asutf8(value, 0)

    def check_primary_utf8(self, value, text, *, compact=True):
        encoded = text.encode('utf-8', 'surrogatepass')
        surrogates = any(0xd800 <= ord(ch) <= 0xdfff for ch in text)
        ascii_only = text.isascii()
        before = (int(not ascii_only), int(compact), int(surrogates),
                  int(ascii_only), len(encoded))
        self.assertEqual(_testcapi.unicode_storage(value), before)
        self.assertEqual(value, text)
        for export in (lambda v: _testcapi.unicode_export(v, self.ALL),
                       _testcapi.unicode_utf8view):
            view = export(value)
            self.check_view(view, text, self.UTF8)
            _testcapi.unicode_view_release(view)
        self.assertEqual(_testcapi.unicode_storage(value), before)

    @support.nomemtest
    def test_replace_ascii_no_match_without_encoding_replacement(self):
        for text in ('日本', '\ud800\udcff'):
            replacement = make_fsr(text)
            before = _testcapi.unicode_storage(replacement)
            self.assertEqual(before[0], 0)  # FSR-primary, UTF-8 still absent
            self.assertEqual(before[4], 0)
            for source, old in (('abc', 'x'), ('abc', '\0'),
                                ('a\0b', 'x'), ('', 'x')):
                replace = source.replace
                for count in (-1, 0, 1, PY_SSIZE_T_MAX):
                    with support.inject_memory_error_cm():
                        result = replace(old, replacement, count)
                    self.assertIs(result, source)
                result = Str(source).replace(old, replacement)
                self.assertIs(type(result), str)
                self.assertEqual(result, source)
            self.assertEqual(_testcapi.unicode_storage(replacement), before)
            self.assertEqual('a\0b'.replace('\0', replacement), 'a' + text + 'b')
            self.assertEqual('axa'.replace('a', replacement, 1), text + 'xa')

    def test_fromkindanddata_primary_utf8(self):
        for text, kind in (('café', self.UCS1), ('日', self.UCS2),
                           ('日\0本', self.UCS2), ('😀', self.UCS4),
                           ('a😀b', self.UCS4), ('\ud800', self.UCS2),
                           ('a\ud800\udc00', self.UCS2)):
            for input_kind in (1, 2, 4):
                if input_kind < kind:
                    continue
                with self.subTest(text=ascii(text), input_kind=input_kind):
                    data = b''.join(
                        ord(ch).to_bytes(input_kind, sys.byteorder) for ch in text)
                    value = _testcapi.unicode_fromkindanddata(input_kind, data)
                    # The constructor owns its copy of the fixed-width input.
                    del data
                    self.check_primary_utf8(value, text)

    def test_fromwidechar_primary_utf8(self):
        api = import_helper.import_module('_testlimitedcapi')
        width = _testcapi.SIZEOF_WCHAR_T
        encoding = f'utf-{width * 8}-' + ('le' if sys.byteorder == 'little' else 'be')
        for text, kind in (('café', self.UCS1), ('日', self.UCS2),
                           ('日\0本', self.UCS2), ('😀', self.UCS4),
                           ('a😀b', self.UCS4), ('\ud800', self.UCS2),
                           ('a\ud800x\udc00', self.UCS2)):
            with self.subTest(text=ascii(text)):
                value = api.unicode_fromwidechar(text.encode(encoding, 'surrogatepass'))
                self.check_primary_utf8(value, text)
        pair = '\ud800\udc00'
        raw = b''.join(ord(ch).to_bytes(width, sys.byteorder) for ch in pair)
        expected = '\U00010000' if width == 2 else pair
        self.check_primary_utf8(api.unicode_fromwidechar(raw), expected)

    def test_copy_and_subclass_encode_fsr(self):
        for text, kind in (('café', self.UCS1), ('日\0本', self.UCS2),
                           ('a😀b', self.UCS4), ('a\ud800\udc00', self.UCS2)):
            for cached in (False, True):
                with self.subTest(text=ascii(text), cached=cached):
                    value = make_fsr(text)
                    if cached:
                        hash(value)
                    before = _testcapi.unicode_storage(value)
                    copy, = value.__getnewargs__()
                    self.check_primary_utf8(copy, text)
                    subclass = Str(value)
                    self.check_primary_utf8(subclass, text, compact=False)
                    copy, = subclass.__getnewargs__()
                    self.check_primary_utf8(copy, text)
                    self.assertEqual(hash(subclass), hash(text))
                    self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_slices_finalize_as_utf8(self):
        for text in ('caféé', '日本語文字列', 'a😀b😀c',
                     'a\ud800\udc00\0z'):
            for factory in (self.make_string, make_fsr, Str):
                for cached in (False, True):
                    value = factory(text)
                    if cached:
                        _testcapi.unicode_materialize_fsr(value)
                    for indices in (slice(1, -1), slice(None, None, 2),
                                    slice(None, None, -1)):
                        with self.subTest(text=ascii(text), factory=factory,
                                          cached=cached, indices=indices):
                            result = value[indices]
                            self.check_primary_utf8(result, text[indices])
            value = make_fsr(' ' + text + ' ')
            self.check_primary_utf8(value.strip(), text)

    @support.nomemtest
    def test_slice_completion_allocation_failure(self):
        # Fail the result allocation or completion, not legacy DATA().
        value = make_fsr('日é😀\udcff' * 4)
        indices = slice(None, None, 2)
        expected = value[indices]
        before = _testcapi.unicode_storage(value)
        failures = successes = 0
        for fail_at in range(6):
            try:
                with support.inject_memory_error_cm(fail_at):
                    result = value[indices]
            except MemoryError:
                failures += 1
            else:
                successes += 1
                self.check_primary_utf8(result, expected)
            self.assertEqual(_testcapi.unicode_storage(value), before)
        self.assertGreater(failures, 0)
        self.assertGreater(successes, 0)

    def test_constructed_utf8_needs_no_encoding_cache(self):
        for text, kind in (('café', self.UCS1), ('日\0本', self.UCS2),
                           ('a😀b', self.UCS4), ('a\ud800\udc00', self.UCS2)):
            for cache in ('hash', 'strict'):
                with self.subTest(text=ascii(text), cache=cache):
                    raw = b''.join(ord(ch).to_bytes(kind, sys.byteorder) for ch in text)
                    value = _testcapi.unicode_fromkindanddata(kind, raw)
                    before = value.__sizeof__()
                    encoded = text.encode('utf-8', 'surrogatepass')
                    if cache == 'hash':
                        self.assertEqual(hash(value), hash(text))
                    elif '\ud800' in text:
                        with self.assertRaises(UnicodeEncodeError):
                            _testcapi.unicode_asutf8(value, 0)
                        self.check_primary_utf8(value, text)
                        continue
                    else:
                        self.assertEqual(_testcapi.unicode_asutf8(value, len(encoded) + 1),
                                         encoded + b'\0')
                    self.assertEqual(value.__sizeof__(), before)
                    view = _testcapi.unicode_export(value, self.ALL)
                    self.check_view(view, text, self.UTF8)
                    _testcapi.unicode_view_release(view)
                    view = _testcapi.unicode_getfsrview(value)
                    self.check_view(view, text, kind)
                    _testcapi.unicode_view_release(view)

    def test_fsr_construction_allocation_failure(self):
        import_helper.import_module('_testlimitedcapi')
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import sys
            import _testcapi as api
            import _testlimitedcapi as limited
            from test.test_capi.test_unicode import make_fsr
            class Str(str):
                pass
            text = 'a日😀\udcff'
            raw = b''.join(ord(ch).to_bytes(4, sys.byteorder) for ch in text)
            width = api.SIZEOF_WCHAR_T
            encoding = f'utf-{width * 8}-' + ('le' if sys.byteorder == 'little' else 'be')
            wide = text.encode(encoding, 'surrogatepass')
            source = make_fsr(text)
            before = api.unicode_storage(source)
            remove_hooks = api.remove_mem_hooks
            for factory, args in ((api.unicode_fromkindanddata, (4, raw)),
                                  (limited.unicode_fromwidechar, (wide,)),
                                  (Str, (source,))):
                failures = successes = 0
                for fail_at in range(8):
                    result = None
                    failed = False
                    try:
                        api.set_nomemory(fail_at, fail_at + 1)
                        result = factory(*args)
                    except MemoryError:
                        failed = True
                    finally:
                        remove_hooks()
                    if failed:
                        failures += 1
                    else:
                        successes += 1
                        assert result == text
                        encoded = text.encode('utf-8', 'surrogatepass')
                        assert api.unicode_storage(result) == (
                            1, int(type(result) is str), 1, 0, len(encoded))
                    assert source == text
                    assert api.unicode_storage(source) == before
                assert failures and successes
        """))

    def test_getfsrview_caches_and_reuses(self):
        for text, kind in (('café', self.UCS1), ('日\0本', self.UCS2),
                           ('a😀b', self.UCS4), ('a\ud800\udc00', self.UCS2)):
            for factory in (self.make_string, Str):
                value = factory(text)
                self.assertEqual(_testcapi.unicode_storage(value)[3], 0)
                view = _testcapi.unicode_getfsrview(value)
                self.check_view(view, text, kind)
                _testcapi.unicode_view_release(view)
                self.assertEqual(_testcapi.unicode_storage(value)[3], 1)
                before = value.__sizeof__()
                view = _testcapi.unicode_getfsrview(value)
                self.check_view(view, text, kind)
                _testcapi.unicode_view_release(view)
                self.assertEqual(value.__sizeof__(), before)
                # Materializing an FSR never changes the UTF-8 preference.
                view = _testcapi.unicode_export(value, self.ALL)
                self.check_view(view, text, self.UTF8)
                _testcapi.unicode_view_release(view)
                view = _testcapi.unicode_export(value, self.FSR)
                self.check_view(view, text, kind)
                _testcapi.unicode_view_release(view)

    def test_utf8view_temporary(self):
        for ch in (0xe9, 0x100, 0xd800, 0x10000):
            value = _testcapi.unicode_new(3, ch)
            before = _testcapi.unicode_storage(value)
            view = _testcapi.unicode_utf8view(value)
            self.check_view(view, chr(ch) * 3, self.UTF8, borrowed=False)
            self.assertEqual(_testcapi.unicode_storage(value), before)
            del value
            self.check_view(view, chr(ch) * 3, self.UTF8, borrowed=False)
            _testcapi.unicode_view_release(view)

    def test_view_lifetime(self):
        import weakref
        for acquire in (lambda s: _testcapi.unicode_export(s, self.ALL),
                        _testcapi.unicode_getfsrview, _testcapi.unicode_utf8view):
            for explicit_release in (False, True):
                value = Str('a日\0\udcff')
                ref = weakref.ref(value)
                view = acquire(value)
                before = _testcapi.unicode_view_info(view)
                del value
                support.gc_collect()
                self.assertIsNotNone(ref())
                self.assertEqual(_testcapi.unicode_view_info(view), before)
                if explicit_release:
                    _testcapi.unicode_view_release(view)
                    _testcapi.unicode_view_release(view)
                    with self.assertRaises(ValueError):
                        _testcapi.unicode_view_info(view)
                else:
                    del view
                support.gc_collect()
                self.assertIsNone(ref())

    def test_invalid_arguments(self):
        for value in (None, b'abc', 42, []):
            with self.assertRaises(TypeError):
                _testcapi.unicode_export(value, self.ALL)
            with self.assertRaises(TypeError):
                _testcapi.unicode_getfsrview(value)
            with self.assertRaises(TypeError):
                _testcapi.unicode_utf8view(value)
        value = self.make_string('日本')
        before = _testcapi.unicode_storage(value)
        for formats in (0, 0x10, self.UCS1, self.UCS4):
            with self.assertRaises(BufferError):
                _testcapi.unicode_export(value, formats)
        self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_allocation_failure_and_noalloc_export(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi as api
            remove_hooks = api.remove_mem_hooks
            for ch in (0xe9, 0x100, 0xd800, 0x10000):
                text = chr(ch) * 3
                for get_view in (api.unicode_getfsrview, api.unicode_utf8view):
                    if get_view == api.unicode_getfsrview:
                        value = text.encode('utf-8', 'surrogatepass').decode(
                            'utf-8', 'surrogatepass')
                    else:
                        value = api.unicode_new(3, ch)
                    before = api.unicode_storage(value)
                    failed = False
                    try:
                        api.set_nomemory(0, 1)
                        get_view(value)
                    except MemoryError:
                        failed = True
                    finally:
                        remove_hooks()
                    assert failed
                    assert api.unicode_storage(value) == before
                    assert value == text
                    view = get_view(value)
                    api.unicode_view_release(view)
                for value in (text.encode('utf-8', 'surrogatepass').decode(
                                  'utf-8', 'surrogatepass'), api.unicode_new(3, ch)):
                    for cached in (False, True):
                        if cached:
                            hash(value)
                            view = api.unicode_getfsrview(value)
                            api.unicode_view_release(view)
                        before = api.unicode_storage(value)
                        try:
                            api.set_nomemory(0, 1)
                            api.unicode_export_noalloc(value)
                        finally:
                            remove_hooks()
                        assert api.unicode_storage(value) == before
        """))

    @threading_helper.requires_working_threading()
    def test_concurrent_views_and_cache_publication(self):
        utf8 = self.make_string('a日\0😀\udcff' * 20)
        fsr = _testcapi.unicode_new(100, 0xd800)
        values = ((utf8, 'a日\0😀\udcff' * 20, self.UCS4),
                  (fsr, '\ud800' * 100, self.UCS2))

        def read():
            for _ in range(20):
                for value, text, kind in values:
                    view = _testcapi.unicode_export(value, self.ALL)
                    format = _testcapi.unicode_view_info(view)[0]
                    self.assertIn(format, (self.UTF8, kind))
                    self.check_view(view, text, format)
                    _testcapi.unicode_view_release(view)
                    view = _testcapi.unicode_getfsrview(value)
                    self.check_view(view, text, kind)
                    _testcapi.unicode_view_release(view)
                    hash(value)
                    view = _testcapi.unicode_utf8view(value)
                    self.check_view(view, text, self.UTF8)
                    _testcapi.unicode_view_release(view)

        threading_helper.run_concurrently(read, nthreads=8)


@unittest.skipIf(_testcapi is None, 'need _testcapi module')
class UTF8StorageTests(unittest.TestCase):
    def make_string(self, text):
        return text.encode('utf-8', 'surrogatepass').decode('utf-8', 'surrogatepass')

    make_fsr = staticmethod(make_fsr)

    def test_fsr_fastpath_results(self):
        text = '\u2000\t日é\0😀\udcff日\u2000'
        for factory in (self.make_string, self.make_fsr, Str):
            value = factory(text)
            for sep in (None, '', '\u2000', '\u2000日', 'é😀\udcff'):
                for method in ('strip', 'lstrip', 'rstrip'):
                    with self.subTest(factory=factory, sep=sep, method=method):
                        result = getattr(value, method)(sep)
                        self.assertEqual(result, getattr(text, method)(sep))
                        self.assertIs(type(result), str)
            for method in ('split', 'rsplit'):
                self.assertEqual(getattr(value, method)('日', 0), [text])
                self.assertIs(type(getattr(value, method)('日', 0)[0]), str)
                with self.assertRaises(ValueError):
                    getattr(value, method)('', 0)
            self.assertEqual(value.expandtabs(3), text.expandtabs(3))
            for needle in ('日', 'é', '\0', '😀', '\udcff', 'missing'):
                self.assertEqual(needle in value, needle in text)
                self.assertEqual(value.count(needle), text.count(needle))
        subclass = Str('a')
        for sep in ('abc', '日'):
            for method in ('split', 'rsplit'):
                self.assertIs(getattr(subclass, method)(sep, 0)[0], subclass)
        unchanged = self.make_fsr('日本' * 32)
        self.assertIs(unchanged.strip(), unchanged)
        self.assertIs(unchanged.expandtabs(), unchanged)
        self.assertIs(unchanged.split('日', 0)[0], unchanged)
        for result in ('{}'.format(unchanged), unchanged.format()):
            self.assertEqual(result, unchanged)
            self.assertEqual(_testcapi.unicode_storage(result)[:4], (1, 1, 0, 0))
        self.assertEqual(_testcapi.unicode_storage(unchanged)[-1], 0)

    def test_unbounded_methods_with_cached_fsr(self):
        # Without start/end arguments, a UTF-8 string is scanned as UTF-8
        # even if an earlier indexed access left an FSR cache behind.
        text = '\u2000\t日é\0😀\udcff日\u2000'
        value = self.make_string(text)
        _testcapi.unicode_materialize_fsr(value)
        self.assertEqual(_testcapi.unicode_storage(value)[:4], (1, 1, 1, 1))
        for needle in ('日', 'é', '\0', '😀', '\udcff', '日\u2000', 'missing'):
            with self.subTest(needle=needle):
                self.assertEqual(needle in value, needle in text)
                self.assertEqual(value.count(needle), text.count(needle))
                self.assertEqual(value.find(needle), text.find(needle))
                self.assertEqual(value.rfind(needle), text.rfind(needle))
                self.assertEqual(value.startswith(needle),
                                 text.startswith(needle))
                self.assertEqual(value.endswith(needle), text.endswith(needle))
        for sep in (None, '\u2000', '\u2000日', 'é😀\udcff'):
            for method in ('strip', 'lstrip', 'rstrip'):
                with self.subTest(sep=sep, method=method):
                    self.assertEqual(getattr(value, method)(sep),
                                     getattr(text, method)(sep))
        self.assertEqual(value.expandtabs(3), text.expandtabs(3))
        self.assertEqual(value.upper(), text.upper())
        self.assertEqual(value.isprintable(), text.isprintable())
        self.assertEqual(value.encode('utf-16', 'surrogatepass'),
                         text.encode('utf-16', 'surrogatepass'))
        self.assertEqual(value.encode('utf-32', 'surrogatepass'),
                         text.encode('utf-32', 'surrogatepass'))
        # Bounded operations still use the cache.
        self.assertEqual(value.find('日', 4), text.find('日', 4))
        self.assertEqual(value.count('日', 1, -1), text.count('日', 1, -1))
        self.assertEqual(value[2:5], text[2:5])

    def test_tailmatch_storage_combinations(self):
        texts = ('a\0b', 'é日😀\udcff', '日日本', '本日日', '')
        for text in texts:
            for needle in texts + (text[:1], text[-1:]):
                for factory in (self.make_string, self.make_fsr):
                    for subfactory in (self.make_string, self.make_fsr):
                        for cached in (False, True):
                            value, sub = factory(text), subfactory(needle)
                            if cached:
                                _testcapi.unicode_materialize_fsr(value)
                                _testcapi.unicode_materialize_fsr(sub)
                            for start, end in ((0, 100), (1, 3), (-2, -1),
                                               (5, 2), (-100, 100)):
                                for method in ('startswith', 'endswith'):
                                    with self.subTest(text=text, needle=needle,
                                                      cached=cached, start=start,
                                                      end=end, method=method):
                                        self.assertEqual(
                                            getattr(value, method)(sub, start, end),
                                            getattr(text, method)(needle, start, end))

    def test_utf8_append_resize(self):
        for initial in ('éé', '日日', '😀😀', '\udcff日'):
            for suffix in ('a', 'é', '日', '😀', '\ud800', '\0'):
                for cache in ('none', 'fsr', 'utf8', 'hash', 'shared'):
                    value = self.make_string(initial)
                    saved = []
                    for i in range(16):
                        if cache == 'fsr':
                            _testcapi.unicode_materialize_fsr(value)
                        elif cache == 'utf8' and not any(
                                0xd800 <= ord(ch) <= 0xdfff for ch in value):
                            _testcapi.unicode_asutf8(value, 0)
                        elif cache == 'hash':
                            hash(value)
                        elif cache == 'shared':
                            saved.append(value)
                        value += suffix
                    expected = initial + suffix * 16
                    with self.subTest(initial=initial, suffix=suffix, cache=cache):
                        self.assertEqual(value, expected)
                        self.assertEqual(len(value), len(expected))
                        self.assertEqual(value.encode('utf-8', 'surrogatepass'),
                                         expected.encode('utf-8', 'surrogatepass'))
                        _testcapi.unicode_materialize_fsr(value)
                        self.assertEqual(list(value), list(expected))
                        for i, old in enumerate(saved):
                            self.assertEqual(old, initial + suffix * i)
        value = self.make_string('日😀')
        value += value
        self.assertEqual(value, '日😀日😀')

    def test_utf8_append_fsr_operand(self):
        for text in ('a', 'é', '日', '😀', '\udcff'):
            for cache in (False, True):
                suffix = self.make_fsr(text * 3)
                if cache:
                    hash(suffix)
                value = self.make_string('日本')
                for i in range(64):
                    value += suffix
                self.assertEqual(value, '日本' + text * (3 * 64))
                self.assertEqual(value.encode('utf-8', 'surrogatepass'),
                                 ('日本' + text * (3 * 64)).encode('utf-8', 'surrogatepass'))
                _testcapi.unicode_materialize_fsr(value)

    @support.nomemtest
    def test_utf8_append_allocation_failure(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import sys, _testcapi as api
            remove = api.remove_mem_hooks
            utf8_suffix = '😀\udcff' * 100
            from test.test_capi.test_unicode import make_fsr
            fsr_suffix = make_fsr(utf8_suffix)
            def append(fail_at, cache):
                value = b'\xe6\x97\xa5\xe6\x9c\xac'.decode()
                if cache:
                    api.unicode_materialize_fsr(value)
                    api.unicode_asutf8(value, 0)
                try:
                    if fail_at >= 0:
                        api.set_nomemory(fail_at, fail_at + 1)
                    value += suffix
                finally:
                    remove()
                assert value == '日本' + suffix
                assert value.encode('utf-8', 'surrogatepass') == (
                    '日本' + suffix).encode('utf-8', 'surrogatepass')
                api.unicode_materialize_fsr(value)
            for suffix in (utf8_suffix, fsr_suffix):
                for _ in range(20):
                    append(-1, True)
                failures = 0
                for cache in (False, True):
                    for fail_at in range(8):
                        try:
                            append(fail_at, cache)
                        except MemoryError:
                            failures += 1
                assert failures
        """))

    def test_join_and_repr_storage(self):
        texts = ('', 'ascii', 'é', '日本', '😀', '\ud800\0\udfff',
                 '\'"\\\t\r\n\x7f\xa0\u2000')
        for cached in (False, True):
            for text in texts:
                fsr = self.make_fsr(text)
                if cached:
                    hash(fsr)
                self.assertEqual(repr(fsr), repr(text))
                self.assertEqual(eval(repr(fsr)), text)
                for sep in ('', ':', '日', '\udcff'):
                    for separator in (self.make_string(sep), self.make_fsr(sep)):
                        parts = [fsr, self.make_string(text), Str(text)] * 3
                        result = separator.join(parts)
                        self.assertEqual(result, sep.join([text] * 9))
                        self.assertIs(type(result), str)
                        self.assertEqual(len(result), len(text) * 9 + len(sep) * 8)
                        self.assertEqual(result.encode('utf-8', 'surrogatepass'),
                                         sep.join([text] * 9).encode('utf-8', 'surrogatepass'))

    def test_join_cached_overestimated_fsr(self):
        for text in ('a', 'é', '日', '😀', '\udcff'):
            value, _ = _testcapi.unicode_writechar('😀', 0, ord(text))
            hash(value)
            for result, expected in ((''.join([value, value]), text * 2),
                                     (value.join(['x'] * 4), text.join(['x'] * 4))):
                self.assertEqual(result, expected)
                self.assertEqual(result.isascii(), expected.isascii())
                self.assertEqual(result.encode('utf-8', 'surrogatepass'),
                                 expected.encode('utf-8', 'surrogatepass'))
                if text == '\udcff':
                    self.assertRaises(UnicodeEncodeError, result.encode)

    @support.nomemtest
    def test_fsr_fastpaths_without_allocation(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import sys, _testcapi as api
            from test.test_capi.test_unicode import make_fsr
            s = make_fsr('日本' * 32)
            p = make_fsr('本日' * 32)
            utf = ('日本' * 32).encode().decode()
            ops = [(s.strip, (), s), (s.expandtabs, (), s),
                   (s.__contains__, ('本',), True), (s.count, ('本',), 32),
                   (utf.startswith, (p,), False), (s.endswith, (p,), False)]
            remove = api.remove_mem_hooks
            for op, args, expected in ops:
                for _ in range(10):
                    op(*args)
                try:
                    api.set_nomemory(0, 1)
                    result = op(*args)
                finally:
                    remove()
                assert result == expected
            assert api.unicode_storage(s)[-1] == 0
        """))

    def test_legacy_fsr_allocation_failure_aborts(self):
        calls = ('api.unicode_materialize_fsr(value)',
                 'api.unicode_materialize_fsr_function(value)',
                 'api.unicode_materialize_fsr_typed(value)',
                 'api.unicode_readchar_macro(value, 0)')
        for text in ('café', '日é', '😀日', '\udcff日'):
            for subclass in (False, True):
                for call in calls:
                    with self.subTest(text=ascii(text), subclass=subclass, call=call):
                        code = textwrap.dedent(f"""
                            import _testcapi as api
                            from test.support import SuppressCrashReport
                            SuppressCrashReport().__enter__()
                            class Str(str):
                                pass
                            value = {text!a}.encode('utf-8', 'surrogatepass').decode(
                                'utf-8', 'surrogatepass')
                            if {subclass}:
                                value = Str(value)
                            assert api.unicode_storage(value)[3] == 0
                            api.set_nomemory(0, 1)
                            {call}
                        """)
                        proc = assert_python_failure('-c', code)
                        self.assertIn(b'Fatal Python error:', proc.err)
                        self.assertIn(b'cannot allocate Unicode fixed-width representation',
                                      proc.err)
                        if sys.platform != 'win32':
                            self.assertEqual(proc.rc, -signal.SIGABRT)

    def test_legacy_fsr_existing_storage_noalloc(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import sys
            import _testcapi as api
            from test.test_capi.test_unicode import make_fsr
            class Str(str):
                pass
            remove_hooks = api.remove_mem_hooks
            for text in ('ascii', 'café', '日é', '😀日', '\udcff日'):
                for factory in (str, Str):
                    cached = factory(text.encode('utf-8', 'surrogatepass').decode(
                        'utf-8', 'surrogatepass'))
                    api.unicode_materialize_fsr(cached)
                    fsr = make_fsr(text)
                    for value in (fsr, cached, factory(fsr)):
                        api.unicode_materialize_fsr(value)
                        before = api.unicode_storage(value)
                        for get_data in (api.unicode_materialize_fsr,
                                         api.unicode_materialize_fsr_function,
                                         api.unicode_materialize_fsr_typed):
                            try:
                                api.set_nomemory(0, 1)
                                get_data(value)
                            finally:
                                remove_hooks()
                            assert api.unicode_storage(value) == before
                            assert value == text
        """))

    def test_readchar_edges_preserve_storage(self):
        readchar = _testlimitedcapi.unicode_readchar
        texts = ('', '\0', 'a', 'é', '日', '😀', '\ud800', '\udcff',
                 'ascii', '\0é\0', 'éxè', '日本語', '😀x🦄',
                 '\ud800x\udcff', 'aé日😀\ud800\0', '日本語😀' * 1024)
        for text in texts:
            expected = [ord(ch) for ch in text]
            for factory in (self.make_string, self.make_fsr):
                for cls in (str, Str):
                    for cached in (False, True):
                        with self.subTest(text=ascii(text), factory=factory,
                                          cls=cls, cached=cached):
                            value = cls(factory(text))
                            if cached:
                                _testcapi.unicode_materialize_fsr(value)
                            before = _testcapi.unicode_storage(value)
                            if (factory == self.make_string and not cached
                                    and any(ch > 127 for ch in expected)
                                    and not (len(expected) == 1
                                             and expected[0] < 256)):
                                self.assertEqual(before[0], 1)
                                self.assertEqual(before[3], 0)
                            for index in (0, len(expected) - 1):
                                if expected:
                                    self.assertEqual(readchar(value, index),
                                                     expected[index])
                                else:
                                    self.assertRaises(IndexError, readchar,
                                                      value, index)
                                self.assertEqual(_testcapi.unicode_storage(value),
                                                 before)
                            for index in (-1, len(expected), len(expected) + 1,
                                          PY_SSIZE_T_MIN, PY_SSIZE_T_MAX):
                                self.assertRaises(IndexError, readchar,
                                                  value, index)
                                self.assertEqual(_testcapi.unicode_storage(value),
                                                 before)
                            if len(expected) > 2:
                                self.assertEqual(readchar(value, 1), expected[1])
                                self.assertEqual(
                                    _testcapi.unicode_storage(value)[3], 1)
        for value in (b'abc', [], 42):
            self.assertRaises(TypeError, readchar, value, 0)

    def test_readchar_fsr_allocation_failure(self):
        import_helper.import_module('_testlimitedcapi')
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            from _testlimitedcapi import unicode_readchar
            # Interior reads still try to allocate a FSR before falling back.
            # Edge reads allocate nothing, leaving the injected failure for
            # the wrapper's PyLong result instead.
            for text, index in (('日😀é', 1), ('é\udcff日', 1)):
                value = text.encode('utf-8', 'surrogatepass').decode(
                    'utf-8', 'surrogatepass')
                assert _testcapi.unicode_storage(value)[3] == 0
                try:
                    _testcapi.set_nomemory(0, 1)
                    ch = unicode_readchar(value, index)
                finally:
                    _testcapi.remove_mem_hooks()
                assert ch == ord(text[index])
                assert _testcapi.unicode_storage(value)[3] == 0
        """))

    def test_write_apis_abort_without_writable_storage(self):
        for mode, cached in ((0, False), (1, False), (1, True),
                             (2, False), (2, True), (3, False), (3, True)):
            with self.subTest(mode=mode, cached=cached):
                code = textwrap.dedent(f"""
                    import _testcapi
                    from test.support import SuppressCrashReport
                    SuppressCrashReport().__enter__()
                    value = '日é'.encode().decode()
                    if {cached}:
                        _testcapi.unicode_materialize_fsr(value)
                    _testcapi.unicode_write_inplace(value, {mode})
                """)
                proc = assert_python_failure('-c', code)
                self.assertNotIn(b'Traceback', proc.err)
                if sys.platform != 'win32':
                    self.assertEqual(proc.rc, -signal.SIGABRT)

    def test_subclass_primary_utf8(self):
        for text in ('', 'ascii\0text', 'éÿ', '日é', '😀日',
                     'x\ud800\udcff\0'):
            for cached in (False, True):
                source = self.make_string(text)
                if cached:
                    _testcapi.unicode_materialize_fsr(source)
                before = _testcapi.unicode_storage(source)
                value = Str(source)
                self.assertEqual(_testcapi.unicode_storage(source), before)
                encoded = text.encode('utf-8', 'surrogatepass')
                surrogate = any(0xd800 <= ord(c) <= 0xdfff for c in text)
                state = (int(not text.isascii()), 0, int(surrogate),
                         int(text.isascii()), len(encoded))
                self.assertEqual(_testcapi.unicode_storage(value), state)
                self.assertEqual(value, text)
                self.assertEqual(hash(value), hash(text))
                self.assertEqual(list(value), list(text))
                self.assertEqual(value.encode('utf-8', 'surrogatepass'), encoded)
                if surrogate:
                    with self.assertRaises(UnicodeEncodeError):
                        _testcapi.unicode_asutf8(value, 0)
                else:
                    self.assertEqual(_testcapi.unicode_asutf8(value, len(encoded) + 1),
                                     encoded + b'\0')
                self.assertEqual(_testcapi.unicode_storage(value), state)
                size = value.__sizeof__()
                _testcapi.unicode_materialize_fsr(value)
                self.assertEqual(_testcapi.unicode_storage(value)[3], 1)
                kind = 1 if max(map(ord, text), default=0) < 256 else (
                    2 if max(map(ord, text)) < 65536 else 4)
                extra = 0 if text.isascii() else (len(text) + 1) * kind
                self.assertEqual(value.__sizeof__(), size + extra)
                self.assertEqual(value, text)
                self.assertEqual(value.encode('utf-8', 'surrogatepass'), encoded)

    def test_subclass_from_writable_fsr(self):
        for ch in (ord('a'), ord('é'), ord('日'), ord('😀'), 0xd800):
            source = _testcapi.unicode_new(3, ch)
            value = Str(source)
            self.assertEqual(value, chr(ch) * 3)
            self.assertEqual(_testcapi.unicode_storage(value),
                             (int(ch >= 128), 0, int(ch == 0xd800), int(ch < 128),
                              len((chr(ch) * 3).encode('utf-8', 'surrogatepass'))))

    def test_subclass_from_overestimated_fsr(self):
        for text in ('a', 'é', '日', '\udcff'):
            source, _ = _testcapi.unicode_writechar('😀', 0, ord(text))
            value = Str(source)
            self.assertEqual(value, text)
            self.assertEqual(value.isascii(), text.isascii())
            self.assertIn(value, text)
            self.assertEqual(hash(value), hash(text))
            self.assertEqual(_testcapi.unicode_storage(value)[2], text == '\udcff')

    def test_widechar_cursor_conversion(self):
        api = import_helper.import_module('_testlimitedcapi')
        width = _testcapi.SIZEOF_WCHAR_T
        encoding = 'utf-16-le' if width == 2 else 'utf-32-le'
        for text in ('é日😀', 'a\0b', '\ud800x\udcff', 'éÿ'):
            encoded = text.encode(encoding, 'surrogatepass')
            units = len(encoded) // width
            for factory in (self.make_string, Str):
                for cached in (False, True):
                    value = factory(text)
                    if cached:
                        _testcapi.unicode_materialize_fsr(value)
                    before = _testcapi.unicode_storage(value)
                    self.assertEqual(api.unicode_aswidechar_null(value, 0), units + 1)
                    for capacity in range(units + 2):
                        expected = encoded[:capacity * width]
                        if capacity > units:
                            expected += bytes(width)
                        self.assertEqual(api.unicode_aswidechar(value, capacity),
                                         (expected.decode(encoding, 'surrogatepass'),
                                          min(capacity, units)))
                    self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_newline_decoder_without_fsr(self):
        import _io

        text = 'é\r\n日\r😀\n\ud800\udcff\0\r'
        for translate in (False, True):
            expected = text.replace('\r\n', '\n').replace('\r', '\n') if translate else text
            for factory in (self.make_string, Str):
                for split in range(len(text) + 1):
                    decoder = _io.IncrementalNewlineDecoder(None, translate)
                    chunks = [factory(text[:split]), factory(text[split:])]
                    before = [_testcapi.unicode_storage(s) for s in chunks]
                    result = decoder.decode(chunks[0], False)
                    result += decoder.decode(chunks[1], True)
                    self.assertEqual(result, expected)
                    self.assertEqual(decoder.newlines, ('\r', '\n', '\r\n'))
                    after = [_testcapi.unicode_storage(s) for s in chunks]
                    self.assertEqual(after[0][:3], before[0][:3])
                    self.assertEqual(after[1][:3], before[1][:3])

    def test_charmap_replacement_without_fsr(self):
        import codecs

        mapping = {ord('é'): 1, ord('😀'): 2, ord('\udcff'): 3}
        for factory in (self.make_string, Str):
            replacement = factory('é😀\udcff')
            before = _testcapi.unicode_storage(replacement)
            def handler(exc):
                return replacement, exc.end
            codecs.register_error('test_utf8_charmap_replacement', handler)
            self.assertEqual(codecs.charmap_encode(
                '日', 'test_utf8_charmap_replacement', mapping),
                (b'\x01\x02\x03', 1))
            self.assertEqual(_testcapi.unicode_storage(replacement), before)
            with self.assertRaises(UnicodeEncodeError):
                codecs.charmap_encode('日', 'test_utf8_charmap_replacement', {})
            self.assertEqual(_testcapi.unicode_storage(replacement), before)

    def test_copy_utf8_storage(self):
        for text in ('é日😀', 'a\0b', 'x\ud800\udcff'):
            for factory in (self.make_string, Str):
                for cached in (False, True):
                    value = factory(text)
                    if cached:
                        _testcapi.unicode_materialize_fsr(value)
                    before = _testcapi.unicode_storage(value)
                    copy, = value.__getnewargs__()
                    self.assertEqual(copy, value)
                    self.assertIs(type(copy), str)
                    self.assertIsNot(copy, value)
                    self.assertEqual(_testcapi.unicode_storage(value), before)
                    if not copy.isascii():
                        self.assertEqual(_testcapi.unicode_storage(copy)[0], 1)
                        self.assertEqual(_testcapi.unicode_storage(copy)[3], 0)

    def test_translate_without_fsr(self):
        api = import_helper.import_module('_testlimitedcapi')
        mapping = {ord('é'): 'é日', ord('日'): None, ord('😀'): None,
                   ord('x'): 0x1f600, ord('y'): ''}
        for text in ('é日😀xy', 'a日z', '\ud800日\udcff', 'xy日'):
            for errors in ('strict', 'ignore', 'replace', 'backslashreplace'):
                for cached in (False, True):
                    with self.subTest(text=ascii(text), errors=errors, cached=cached):
                        value = self.make_string(text)
                        if cached:
                            _testcapi.unicode_materialize_fsr(value)
                        before = _testcapi.unicode_storage(value)
                        try:
                            expected = api.unicode_translate(Str(text), mapping, errors)
                        except UnicodeTranslateError:
                            with self.assertRaises(UnicodeTranslateError):
                                api.unicode_translate(value, mapping, errors)
                        else:
                            self.assertEqual(api.unicode_translate(value, mapping, errors),
                                             expected)
                        self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_translate_utf8_rewind(self):
        import codecs
        api = import_helper.import_module('_testlimitedcapi')
        for materialize in (False, True):
            value = self.make_string('é日😀z')
            calls = []
            def handler(exc):
                calls.append((exc.start, exc.end))
                if materialize:
                    _testcapi.unicode_materialize_fsr(value)
                return '<>', 0 if len(calls) == 1 else exc.end
            codecs.register_error('test_utf8_translate_rewind', handler)
            self.assertEqual(api.unicode_translate(
                value, {ord('日'): None, ord('😀'): None},
                'test_utf8_translate_rewind'), 'é<>é<>z')
            self.assertEqual(calls, [(1, 3), (1, 3)])
            self.assertEqual(_testcapi.unicode_storage(value)[3], materialize)

    def test_unicode_error_display_without_fsr(self):
        for char, escaped in (('é', r'\xe9'), ('日', r'\u65e5'),
                              ('😀', r'\U0001f600'), ('\udcff', r'\udcff')):
            for factory in (self.make_string, Str):
                value = factory('ab' + char + 'z')
                before = _testcapi.unicode_storage(value)
                encode = UnicodeEncodeError('ascii', value, 2, 3, 'reason')
                translate = UnicodeTranslateError(value, 2, 3, 'reason')
                self.assertEqual(str(encode),
                                 f"'ascii' codec can't encode character '{escaped}' "
                                 "in position 2: reason")
                self.assertEqual(str(translate),
                                 f"can't translate character '{escaped}' "
                                 "in position 2: reason")
                self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_utf8_surrogate_encoding_without_fsr(self):
        for text in ('é日😀', 'é\ud800\udcffz', '\udc80\udcff\ud800',
                     '\ud800' * 100, '😀\ud800日\udcff'):
            for errors in ('strict', 'replace', 'ignore', 'surrogatepass',
                           'surrogateescape', 'backslashreplace', 'xmlcharrefreplace'):
                for cached in (False, True):
                    with self.subTest(text=ascii(text), errors=errors, cached=cached):
                        value = self.make_string(text)
                        if cached:
                            _testcapi.unicode_materialize_fsr(value)
                        before = _testcapi.unicode_storage(value)
                        try:
                            expected = Str(text).encode('utf-8', errors)
                        except UnicodeEncodeError as exc:
                            with self.assertRaises(UnicodeEncodeError) as caught:
                                value.encode('utf-8', errors)
                            self.assertEqual((caught.exception.start, caught.exception.end),
                                             (exc.start, exc.end))
                        else:
                            self.assertEqual(value.encode('utf-8', errors), expected)
                        self.assertEqual(_testcapi.unicode_storage(value), before)
            if any(0xd800 <= ord(ch) <= 0xdfff for ch in text):
                value = self.make_string(text)
                before = _testcapi.unicode_storage(value)
                with self.assertRaises(UnicodeEncodeError):
                    _testcapi.unicode_asutf8(value, 0)
                self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_utf8_surrogate_encoding_rewind(self):
        import codecs

        for replacement in ('x', b'x'):
            for materialize in (False, True):
                value = self.make_string('é\ud800\udcff😀z')
                calls = []
                def handler(exc):
                    calls.append((exc.start, exc.end))
                    if materialize:
                        _testcapi.unicode_materialize_fsr(value)
                    return replacement, 0 if len(calls) == 1 else exc.end
                codecs.register_error('test_utf8_surrogate_rewind', handler)
                self.assertEqual(value.encode('utf-8', 'test_utf8_surrogate_rewind'),
                                 'éxéx😀z'.encode())
                self.assertEqual(calls, [(1, 3), (1, 3)])
                self.assertEqual(_testcapi.unicode_storage(value)[3], materialize)

    def test_utf16_utf32_encode_without_fsr(self):
        for encoding in ('utf-16', 'utf-16-le', 'utf-16-be',
                         'utf-32', 'utf-32-le', 'utf-32-be'):
            for text in ('éÿ', 'a日😀b', '\ud800日\udcff', '😀\0日'):
                for errors in ('strict', 'ignore', 'replace', 'backslashreplace',
                               'surrogatepass'):
                    for cached in (False, True):
                        with self.subTest(encoding=encoding, text=ascii(text),
                                          errors=errors, cached=cached):
                            value = self.make_string(text)
                            if cached:
                                _testcapi.unicode_materialize_fsr(value)
                            before = _testcapi.unicode_storage(value)
                            try:
                                expected = Str(text).encode(encoding, errors)
                            except UnicodeEncodeError:
                                with self.assertRaises(UnicodeEncodeError):
                                    value.encode(encoding, errors)
                            else:
                                self.assertEqual(value.encode(encoding, errors), expected)
                            self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_utf16_utf32_encode_utf8_rewind(self):
        import codecs

        for encoding in ('utf-16', 'utf-16-le', 'utf-16-be',
                         'utf-32', 'utf-32-le', 'utf-32-be'):
            raw_encoding = encoding
            if encoding in ('utf-16', 'utf-32'):
                raw_encoding += '-le' if sys.byteorder == 'little' else '-be'
            for replacement in ('x', 'x'.encode(raw_encoding)):
                for materialize in (False, True):
                    value = self.make_string('日\ud800😀\udcff')
                    calls = []
                    def handler(exc):
                        calls.append((exc.start, exc.end))
                        if materialize:
                            _testcapi.unicode_materialize_fsr(value)
                        return replacement, 0 if len(calls) == 1 else exc.end
                    codecs.register_error('test_utf8_utf16_utf32_rewind', handler)
                    self.assertEqual(value.encode(encoding, 'test_utf8_utf16_utf32_rewind'),
                                     '日x日x😀x'.encode(encoding))
                    self.assertEqual(calls, [(1, 2), (1, 2), (3, 4)])
                    self.assertEqual(_testcapi.unicode_storage(value)[3], materialize)

    def test_utf16_rewind_nonbmp_capacity(self):
        import codecs

        for encoding in ('utf-16', 'utf-16-le', 'utf-16-be'):
            for cached in (False, True):
                value = self.make_string('😀' * 1000 + '\ud800')
                if cached:
                    _testcapi.unicode_materialize_fsr(value)
                calls = []
                def handler(exc):
                    calls.append((exc.start, exc.end))
                    return 'x', 0 if len(calls) == 1 else exc.end
                codecs.register_error('test_utf16_nonbmp_capacity', handler)
                self.assertEqual(value.encode(encoding, 'test_utf16_nonbmp_capacity'),
                                 (('😀' * 1000 + 'x') * 2).encode(encoding))
                self.assertEqual(calls, [(1000, 1001), (1000, 1001)])

    def test_charmap_encode_without_fsr(self):
        import codecs

        table = ''.join(map(chr, range(256)))
        mappings = (codecs.charmap_build(table),
                    dict(zip(map(ord, table), range(256))))
        for mapping in mappings:
            for text in ('éÿ', 'a日😀b', '\ud800日é\udcff', '日' * 100):
                for errors in ('strict', 'ignore', 'replace', 'backslashreplace',
                               'xmlcharrefreplace'):
                    with self.subTest(text=ascii(text), errors=errors, mapping=type(mapping)):
                        value = self.make_string(text)
                        before = _testcapi.unicode_storage(value)
                        try:
                            expected = codecs.charmap_encode(Str(text), errors, mapping)
                        except UnicodeEncodeError:
                            with self.assertRaises(UnicodeEncodeError):
                                codecs.charmap_encode(value, errors, mapping)
                        else:
                            self.assertEqual(codecs.charmap_encode(value, errors, mapping),
                                             expected)
                        self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_charmap_encode_utf8_rewind(self):
        import codecs

        table = ''.join(map(chr, range(256)))
        mappings = (codecs.charmap_build(table),
                    dict(zip(map(ord, table), range(256))))
        for mapping in mappings:
            for replacement in ('é', b'!'):
                for materialize in (False, True):
                    value = self.make_string('é日😀z')
                    calls = []
                    def handler(exc):
                        calls.append((exc.start, exc.end))
                        if materialize:
                            _testcapi.unicode_materialize_fsr(value)
                        return replacement, 0 if len(calls) == 1 else exc.end
                    codecs.register_error('test_utf8_charmap_rewind', handler)
                    encoded = (replacement.encode('latin1')
                               if isinstance(replacement, str) else replacement)
                    self.assertEqual(codecs.charmap_encode(
                        value, 'test_utf8_charmap_rewind', mapping),
                        ((b'\xe9' + encoded) * 2 + b'z', 4))
                    self.assertEqual(calls, [(1, 3), (1, 3)])
                    self.assertEqual(_testcapi.unicode_storage(value)[3], materialize)

    def test_charmap_default_without_fsr(self):
        import codecs

        for text in ('éÿ', 'a日😀b', 'a\udc80\udcffz'):
            for errors in ('strict', 'replace', 'ignore', 'backslashreplace',
                           'xmlcharrefreplace', 'surrogateescape'):
                with self.subTest(text=ascii(text), errors=errors):
                    value = self.make_string(text)
                    before = _testcapi.unicode_storage(value)
                    try:
                        expected = text.encode('latin1', errors)
                    except UnicodeEncodeError:
                        with self.assertRaises(UnicodeEncodeError):
                            codecs.charmap_encode(value, errors, None)
                    else:
                        self.assertEqual(codecs.charmap_encode(value, errors, None),
                                         (expected, len(value)))
                    self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_ucs1_encode_without_fsr(self):
        import codecs

        for encoding in ('ascii', 'latin1'):
            for errors in ('replace', 'ignore', 'backslashreplace',
                           'xmlcharrefreplace', 'surrogateescape'):
                for text in ('éÿ', 'a日😀b日', 'a\udc80\udcffz', '\0日'):
                    value = self.make_string(text)
                    before = _testcapi.unicode_storage(value)
                    try:
                        expected = text.encode(encoding, errors)
                    except UnicodeEncodeError:
                        with self.assertRaises(UnicodeEncodeError):
                            value.encode(encoding, errors)
                    else:
                        self.assertEqual(value.encode(encoding, errors), expected)
                    self.assertEqual(_testcapi.unicode_storage(value), before)

        calls = []
        replacement = self.make_string('éÿ')
        def handler(exc):
            calls.append((exc.start, exc.end))
            return replacement, 0 if len(calls) == 1 else exc.end
        codecs.register_error('test_utf8_ucs1_rewind', handler)
        value = self.make_string('a日b')
        self.assertEqual(value.encode('latin1', 'test_utf8_ucs1_rewind'),
                         b'a\xe9\xffa\xe9\xffb')
        self.assertEqual(calls, [(1, 2), (1, 2)])
        self.assertEqual(_testcapi.unicode_storage(value)[3], 0)
        self.assertEqual(_testcapi.unicode_storage(replacement)[3], 0)

    def test_codec_replacement_utf8_output(self):
        import codecs

        for size in (0, 1, 5):
            exc = UnicodeTranslateError('日' * size, 0, size, 'test')
            result, end = codecs.replace_errors(exc)
            self.assertEqual(result, '\ufffd' * size)
            self.assertEqual(end, size)
            if size:
                self.assertEqual(_testcapi.unicode_storage(result)[0], 1)
                self.assertEqual(_testcapi.unicode_storage(result)[3], 0)
            exc = UnicodeEncodeError('ascii', '日' * size, 0, size, 'test')
            self.assertEqual(codecs.replace_errors(exc), ('?' * size, size))

    def test_whitespace_split_utf8_views(self):
        text = '\u2003é\t日\x85😀\r\n\udcff\u3000'
        words = ['é', '日', '😀', '\udcff']
        for factory in (self.make_string, Str):
            for cached in (False, True):
                value = factory(text)
                if cached:
                    _testcapi.unicode_materialize_fsr(value)
                before = _testcapi.unicode_storage(value)
                self.assertEqual(value.split(), words)
                self.assertEqual(value.rsplit(), words)
                self.assertEqual(value.split(None, 0), [text[1:]])
                self.assertEqual(value.rsplit(None, 0), [text[:-1]])
                self.assertEqual(value.split(None, 1), ['é', text[3:]])
                self.assertEqual(value.rsplit(None, 1), [text[:-4], '\udcff'])
                self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_splitlines_utf8_views(self):
        endings = ('\n', '\r', '\r\n', '\v', '\f', '\x1c', '\x1d',
                   '\x1e', '\x85', '\u2028', '\u2029')
        line = 'é日😀\udcff\0'
        text = ''.join(line + ending for ending in endings) + line
        for factory in (self.make_string, Str):
            for materialize in (False, True):
                value = factory(text)
                if materialize:
                    _testcapi.unicode_materialize_fsr(value)
                before = _testcapi.unicode_storage(value)
                self.assertEqual(value.splitlines(), [line] * (len(endings) + 1))
                self.assertEqual(value.splitlines(True),
                                 [line + end for end in endings] + [line])
                self.assertEqual(_testcapi.unicode_storage(value), before)
                for short_text, expected in (('', []), ('\r\n', ['']),
                                             ('\r\r\n', ['', '']),
                                             ('日', ['日'])):
                    self.assertEqual(factory(short_text).splitlines(), expected)

    def test_zfill_utf8(self):
        cases = [('', 1, '0'), ('+', 3, '+00'), ('-', 1, '-'),
                 ('-12', 5, '-0012'), ('+é日😀', 7, '+000é日😀'),
                 ('-\udcff', 4, '-00\udcff'), ('\ud800', 3, '00\ud800'),
                 ('\0+', 4, '00\0+'), ('−12', 5, '00−12')]
        for text, width, expected in cases:
            for factory in (self.make_string, Str):
                for materialize in (False, True):
                    with self.subTest(text=text, factory=factory,
                                      materialize=materialize):
                        value = factory(text)
                        if materialize:
                            _testcapi.unicode_materialize_fsr(value)
                        before = _testcapi.unicode_storage(value)
                        result = value.zfill(width)
                        self.assertEqual(result, expected)
                        self.assertIs(type(result), str)
                        self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_specialized_iteration_without_fsr(self):
        def collect(value, materialize):
            result = []
            for ch in value:
                result.append(ch)
                if materialize and len(result) == 1:
                    _testcapi.unicode_materialize_fsr(value)
            return result

        def delegate(value):
            yield from value

        for _ in range(100):
            collect('warmup', False)
            list(delegate('warmup'))
        for text in ('', 'a\0z', 'é日😀', '\ud800x\udcff'):
            expected = [text[i] for i in range(len(text))]
            for factory in (self.make_string, Str):
                value = factory(text)
                before = _testcapi.unicode_storage(value)
                self.assertEqual(collect(value, False), expected)
                self.assertEqual(list(delegate(value)), expected)
                self.assertEqual(_testcapi.unicode_storage(value), before)
                self.assertEqual(collect(value, True), expected)
                self.assertEqual(collect(value, False), expected)
                self.assertEqual(list(delegate(value)), expected)

    def test_equal_utf8_fallback(self):
        api = import_helper.import_module('_testlimitedcapi')
        equal = api.unicode_equaltoutf8andsize
        for text in ('a\0é߿ࠀ日😀\U0010ffff', '\ud800', 'é\udcff'):
            for factory in (self.make_string, Str):
                value = factory(text)
                before = _testcapi.unicode_storage(value)
                encoded = text.encode('utf-8', 'surrogatepass')
                valid = not any(0xd800 <= ord(ch) <= 0xdfff for ch in text)
                self.assertEqual(equal(value, encoded), valid)
                for i in range(len(encoded)):
                    self.assertEqual(equal(value, encoded[:i]), 0)
                    changed = encoded[:i] + bytes([encoded[i] ^ 0x80]) + encoded[i+1:]
                    self.assertEqual(equal(value, changed), 0)
                self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_percent_format_utf8(self):
        def fsr(text):
            return _testcapi.unicode_copycharacters(text, 0, text, 0, len(text))[0]

        cases = (
            ('日😀\udcff\0', (), '日😀\udcff\0'),
            ('日%%😀%s\udcff', ('é日',), '日%😀é日\udcff'),
            ('日%*.*s😀', (5, 2, 'é😀語'), '日   é😀😀'),
            ('日%#08x/%+.2f/%c', (42, 1.5, 0xd800), '日0x00002a/+1.50/\ud800'),
            ('日%(é(😀)\udcff\0)s末', {'é(😀)\udcff\0': '値'}, '日値末'),
            ('%(日)s/%(😀)d', {'日': '語', '😀': 42}, '語/42'),
        )
        for factory in (self.make_string, Str, fsr):
            for text, args, expected in cases:
                for cached in (False, True):
                    with self.subTest(factory=factory, text=ascii(text), cached=cached):
                        value = factory(text)
                        if cached:
                            _testcapi.unicode_materialize_fsr(value)
                        before = _testcapi.unicode_storage(value)
                        self.assertEqual(value % args, expected)
                        self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_percent_format_utf8_error_positions(self):
        prefix = '日😀\udcff\0'
        cases = (
            ('%', (1,), 'stray % at position 4'),
            ('%10', (1,), 'stray % at position 4'),
            ('%(日', {}, 'stray % or incomplete format key at position 4'),
            ('%q', (1,), 'unsupported format %q at position 4'),
            ('%😀', (1,), "stray % at position 4 or unexpected format "
                          "character '😀' (U+1F600) at position 5"),
            ('%\udcff', (1,), 'stray % at position 4 or unexpected format '
                              'character U+DCFF at position 5'),
        )
        def fsr(text):
            return _testcapi.unicode_copycharacters(text, 0, text, 0, len(text))[0]

        for factory in (self.make_string, Str, fsr):
            for suffix, args, message in cases:
                value = factory(prefix + suffix)
                before = _testcapi.unicode_storage(value)
                with self.assertRaises(ValueError) as cm:
                    value % args
                self.assertEqual(str(cm.exception), message)
                self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_percent_format_utf8_cache_publication(self):
        for factory in (self.make_string, Str):
            value = factory('日%(😀)s\udcff%(語)s末')
            class Mapping:
                def __getitem__(self, key):
                    _testcapi.unicode_materialize_fsr(value)
                    return key
            self.assertEqual(value % Mapping(), '日😀\udcff語末')

    def test_ast_percent_format_without_fsr(self):
        import ast

        for text in ('日😀%s\udcff', '\ud800%% %r末'):
            value = self.make_string(text)
            tree = ast.parse("'template' % (x,)", mode='eval')
            tree.body.left.value = value
            before = _testcapi.unicode_storage(value)
            code = compile(tree, '<test>', 'eval')
            self.assertEqual(_testcapi.unicode_storage(value), before)
            self.assertEqual(eval(code, {'x': 'é😀'}), text % ('é😀',))

    def test_brace_format_utf8(self):
        def fsr(text):
            return _testcapi.unicode_copycharacters(text, 0, text, 0, len(text))[0]

        cases = (
            ('日😀\udcff\0', (), {}, '日😀\udcff\0'),
            ('日{{語}}{0}😀', ('é\ud800',), {}, '日{語}é\ud800😀'),
            ('{１}/{٠}', ('零', '一'), {}, '一/零'),
            ('{0[é]}/{0[١]}', ({'é': '値', 1: '一'},), {}, '値/一'),
            ('{0:\udcff>3}', ('日',), {}, '\udcff\udcff日'),
            ('日{日:{埋}^{幅}}末', (), {'日': '語', '埋': '😀', '幅': 5},
             '日😀😀語😀😀末'),
            ('日{0:08x}/{1:.2f}', (42, 1.25), {}, '日0000002a/1.25'),
        )
        for factory in (self.make_string, Str, fsr):
            for text, args, kwargs, expected in cases:
                for cached in (False, True):
                    with self.subTest(factory=factory, text=ascii(text), cached=cached):
                        value = factory(text)
                        if cached:
                            _testcapi.unicode_materialize_fsr(value)
                        before = _testcapi.unicode_storage(value)
                        self.assertEqual(value.format(*args, **kwargs), expected)
                        if not args:
                            self.assertEqual(value.format_map(kwargs), expected)
                        self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_brace_format_utf8_callbacks(self):
        for factory in (self.make_string, Str):
            value = factory('日{名前.属性[é]:😀\udcff}末')
            class Field:
                def __format__(self, spec):
                    self_test.assertEqual(spec, '😀\udcff')
                    return spec
            class Item:
                属性 = {'é': Field()}
            class Mapping:
                def __getitem__(self, key):
                    self_test.assertEqual(key, '名前')
                    _testcapi.unicode_materialize_fsr(value)
                    return Item()
            self_test = self
            self.assertEqual(value.format_map(Mapping()), '日😀\udcff末')

    def test_brace_format_utf8_iterator_lifetime(self):
        import _string
        import gc

        def fsr(text):
            return _testcapi.unicode_copycharacters(text, 0, text, 0, len(text))[0]

        for factory in (self.make_string, Str, fsr):
            value = factory('日{名前!r:😀>5}\udcff{０}末')
            before = _testcapi.unicode_storage(value)
            iterator = _string.formatter_parser(value)
            self.assertEqual(next(iterator), ('日', '名前', '😀>5', 'r'))
            self.assertEqual(_testcapi.unicode_storage(value), before)
            _testcapi.unicode_materialize_fsr(value)
            del value
            gc.collect()
            self.assertEqual(list(iterator),
                             [('\udcff', '０', '', None), ('末', None, None, None)])

            value = factory('１.属性[é\udcff][٠].末')
            before = _testcapi.unicode_storage(value)
            first, iterator = _string.formatter_field_name_split(value)
            self.assertEqual(first, 1)
            self.assertEqual(next(iterator), (True, '属性'))
            self.assertEqual(_testcapi.unicode_storage(value), before)
            _testcapi.unicode_materialize_fsr(value)
            del value
            gc.collect()
            self.assertEqual(list(iterator),
                             [(False, 'é\udcff'), (False, 0), (True, '末')])

    def test_brace_format_utf8_iterator_after_error(self):
        import _string

        for ch in ('é', '日', '😀', '\udcff'):
            iterator = _string.formatter_parser('{0!r' + ch + '}末')
            with self.assertRaisesRegex(ValueError, "expected ':'"):
                next(iterator)
            with self.assertRaisesRegex(ValueError, "Single '}'"):
                next(iterator)
            self.assertEqual(list(iterator), [('末', None, None, None)])

            first, iterator = _string.formatter_field_name_split('根[é]' + ch + '.末')
            self.assertEqual(first, '根')
            self.assertEqual(next(iterator), (False, 'é'))
            with self.assertRaisesRegex(ValueError, 'may follow'):
                next(iterator)
            self.assertEqual(list(iterator), [(True, '末')])

    def test_brace_format_utf8_allocation_failures(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _string
            import _testcapi
            text = '日{名前!s:😀>5}\udcff'
            field = '名前.属性[é\udcff][٠]'
            def fsr(s):
                return _testcapi.unicode_copycharacters(s, 0, s, 0, len(s))[0]
            remove_hooks = _testcapi.remove_mem_hooks
            for factory in (str, fsr):
                value, name = factory(text), factory(field)
                def split():
                    first, rest = _string.formatter_field_name_split(name)
                    return first, list(rest)
                operations = (
                    lambda: value.format_map({'名前': '語'}),
                    lambda: list(_string.formatter_parser(value)),
                    split,
                )
                for operation in operations:
                    expected = operation()
                    for fail_at in range(30):
                        try:
                            _testcapi.set_nomemory(fail_at, fail_at + 1)
                            operation()
                        except MemoryError:
                            pass
                        finally:
                            remove_hooks()
                        assert operation() == expected
        """))

    def test_format_spec_without_fsr(self):
        cases = [('日', '😀>４', '😀😀😀日'),
                 (42, '\udcff>５d', '\udcff' * 3 + '42'),
                 (1.25, '>８.１f', '     1.2'),
                 (42, '０' * 10000 + '５d', '   42')]
        for value, text, expected in cases:
            for factory in (self.make_string, Str):
                spec = factory(text)
                before = _testcapi.unicode_storage(spec)
                self.assertEqual(format(value, spec), expected)
                self.assertEqual(_testcapi.unicode_storage(spec), before)
        for text in ('😀>４xx', '>１２.日f', '９' * 100):
            spec = self.make_string(text)
            before = _testcapi.unicode_storage(spec)
            with self.assertRaises(ValueError):
                format(42, spec)
            self.assertEqual(_testcapi.unicode_storage(spec), before)

    def test_marshal_without_fsr(self):
        import marshal

        for text in ('ascii', 'a' * 300, 'é日😀', 'a\0b', '\ud800\udcff'):
            for version in range(marshal.version + 1):
                with self.subTest(text=text, version=version):
                    value = self.make_string(text)
                    before = _testcapi.unicode_storage(value)
                    encoded = marshal.dumps(value, version)
                    self.assertEqual(marshal.loads(encoded), value)
                    self.assertEqual(_testcapi.unicode_storage(value), before)
                    if version == 0:
                        payload = text.encode('utf-8', 'surrogatepass')
                        self.assertEqual(encoded, b'u' +
                                         len(payload).to_bytes(4, 'little') + payload)

    def test_maketrans_without_fsr(self):
        for factory in (self.make_string, Str):
            with self.subTest(factory=factory):
                x = factory('é日😀\ud800é')
                y = factory('a語\udcff😀b')
                z = factory('日\ud800')
                before = [_testcapi.unicode_storage(v) for v in (x, y, z)]
                self.assertEqual(str.maketrans(x, y, z), {
                    ord('é'): ord('b'), ord('日'): None,
                    ord('😀'): ord('\udcff'), ord('\ud800'): None,
                })
                self.assertEqual([_testcapi.unicode_storage(v)
                                  for v in (x, y, z)], before)
        for text in ('日', '😀', '\ud800', '\udcff'):
            key = self.make_string(text)
            self.assertEqual(str.maketrans({key: 'value'}),
                             {ord(text): 'value'})
            self.assertEqual(_testcapi.unicode_storage(key)[3], 0)

    def test_numeric_input_without_fsr(self):
        for convert, text, expected in (
            (int, '\u2003-１２٣\u2002', -123),
            (float, '\u2003１２.٥\u2002', 12.5),
            (complex, '１２+٣j', 12+3j),
        ):
            for factory in (self.make_string, Str):
                with self.subTest(convert=convert, factory=factory):
                    value = factory(text)
                    before = _testcapi.unicode_storage(value)
                    self.assertEqual(convert(value), expected)
                    self.assertEqual(_testcapi.unicode_storage(value), before)
        for text in ('１２\ud800', '１２日', '１２\x7f'):
            value = self.make_string(text)
            with self.assertRaises(ValueError):
                int(value)
            self.assertEqual(_testcapi.unicode_storage(value)[3], 0)

    def test_syntaxerror_basename_without_fsr(self):
        import os
        for tail in ('file.py', '日😀\udcff.py', ''):
            for factory in (self.make_string, Str):
                with self.subTest(tail=ascii(tail), factory=factory):
                    filename = factory(os.sep.join(('日', '😀', tail)))
                    before = _testcapi.unicode_storage(filename)
                    error = SyntaxError('bad', (filename, 3, 1, 'x'))
                    self.assertEqual(str(error), f'bad ({tail}, line 3)')
                    self.assertEqual(_testcapi.unicode_storage(filename)[:3], before[:3])

    def test_encode_and_ucs4_without_fsr(self):
        for text in ('café', '日😀', 'a\0b', 'a\ud800\udcffb'):
            for factory in (self.make_string, Str):
                for encoding in ('utf-7', 'unicode_escape', 'raw_unicode_escape'):
                    with self.subTest(text=ascii(text), factory=factory,
                                      encoding=encoding):
                        value = factory(text)
                        before = _testcapi.unicode_storage(value)
                        self.assertEqual(value.encode(encoding), text.encode(encoding))
                        self.assertEqual(_testcapi.unicode_storage(value), before)
                value = factory(text)
                before = _testcapi.unicode_storage(value)
                self.assertEqual(_testcapi.unicode_asucs4copy(value), text + '\0')
                self.assertEqual(_testcapi.unicode_asucs4(value, len(text), 1),
                                 text + '\0')
                self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_fromhex_without_fsr(self):
        for cls in (bytes, bytearray):
            for factory in (self.make_string, Str):
                for char in ('é', '日', '😀', '\udcff'):
                    value = factory('00 12' + char + '34')
                    before = _testcapi.unicode_storage(value)
                    with self.assertRaisesRegex(ValueError, 'position 5'):
                        cls.fromhex(value)
                    self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_single_character_consumers_without_fsr(self):
        for text in ('日', '😀', '\ud800', '\udcff'):
            for factory in (self.make_string, Str):
                with self.subTest(text=ascii(text), factory=factory):
                    value = factory(text)
                    before = _testcapi.unicode_storage(value)
                    self.assertEqual(_testcapi.getargs_C(value), ord(text))
                    self.assertEqual('%c' % value, text)
                    self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_module_consumers_without_fsr(self):
        import datetime
        import operator
        import types

        for factory in (self.make_string, Str):
            for text in ('日.😀', '.日', '日.', '日..😀', '日.\udcff'):
                with self.subTest(text=ascii(text), factory=factory):
                    root = types.SimpleNamespace()
                    obj = root
                    parts = text.split('.')
                    for name in parts[:-1]:
                        child = types.SimpleNamespace()
                        setattr(obj, name, child)
                        obj = child
                    setattr(obj, parts[-1], 42)
                    value = factory(text)
                    before = _testcapi.unicode_storage(value)
                    self.assertEqual(operator.attrgetter(value)(root), 42)
                    self.assertEqual(_testcapi.unicode_storage(value)[:3], before[:3])
            for separator in ('日', '😀', '\ud800', '\udcff'):
                value = factory('2026-01-02' + separator + '03:04:05')
                before = _testcapi.unicode_storage(value)
                self.assertEqual(datetime.datetime.fromisoformat(value),
                                 datetime.datetime(2026, 1, 2, 3, 4, 5))
                self.assertEqual(_testcapi.unicode_storage(value)[:3], before[:3])

    def test_json_without_fsr(self):
        import json
        _json = import_helper.import_module('_json')
        scanner = _json.make_scanner(json.JSONDecoder())
        for factory in (self.make_string, Str):
            for text in ('café', '日😀', 'a\0\nb', '\ud800\udcff', '"\\日'):
                with self.subTest(factory=factory, text=ascii(text)):
                    value = factory(text)
                    before = _testcapi.unicode_storage(value)
                    for ascii_only, encode in (
                        (False, _json.encode_basestring),
                        (True, _json.encode_basestring_ascii),
                    ):
                        encoded = encode(value)
                        encode_python = (json.encoder.py_encode_basestring_ascii
                                         if ascii_only else
                                         json.encoder.py_encode_basestring)
                        expected = encode_python(text)
                        self.assertEqual(encoded, expected)
                        self.assertEqual(json.dumps(value, ensure_ascii=ascii_only),
                                         expected)
                        document = factory('日😀[' + encoded + ',12.5,true]')
                        doc_before = _testcapi.unicode_storage(document)
                        decoded = json.decoder.py_scanstring(expected, 1)[0]
                        self.assertEqual(scanner(document, 2),
                                         ([decoded, 12.5, True], len(document)))
                        self.assertEqual(_testcapi.unicode_storage(document),
                                         doc_before)
                    self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_json_word_scan_boundaries(self):
        import json
        import _json
        chars = ''.join(map(chr, range(256))) + '\u0100\u07ff\u0800日😀\ud800\udfff'
        for pad in range(17):
            for ch in chars:
                text = 'a' * pad + ch + 'z' * (32 - pad)
                for encode, reference in (
                    (_json.encode_basestring, json.encoder.py_encode_basestring),
                    (_json.encode_basestring_ascii,
                     json.encoder.py_encode_basestring_ascii),
                ):
                    self.assertEqual(encode(self.make_string(text)), reference(text))
            for size in range(33):
                text = 'a' * size
                self.assertEqual(_json.encode_basestring(text), '"' + text + '"')
                self.assertEqual(json.loads('"' + text + '"'), text)
            # A control byte is legal only for non-strict scanstring.
            text = 'a' * pad + '\0\x1f' + '日' * 9
            document = '"' + text + '"'
            self.assertEqual(_json.scanstring(document, 1, False),
                             (text, len(document)))
            with self.assertRaises(json.JSONDecodeError) as caught:
                _json.scanstring(document, 1, True)
            self.assertEqual(caught.exception.pos, pad + 1)

    def test_json_decoded_utf8_metadata(self):
        import json
        import _json
        for text in ('', 'ascii', '\x7f', '\x80', 'é', 'ÿ', '\u0100',
                     '\u07ff', '\u0800', '\ud7ff', '\ud800', '\udfff',
                     '\ue000', '\uffff', '\U00010000', '\U0010ffff',
                     '😀\ud800', '\udfff😀', 'ÿ\n日\0😀'):
            for factory in (self.make_string, make_fsr, Str):
                for ascii_only in (False, True):
                    document = json.dumps(text, ensure_ascii=ascii_only)
                    # Prefix changes byte offsets without changing JSON indices.
                    value = factory('日😀' + document + 'trailing')
                    result, end = _json.scanstring(value, 3)
                    self.assertEqual((result, end), (text, 2 + len(document)))
                    self.assertEqual(result.isascii(), text.isascii())
                    self.assertEqual(result.encode('utf-8', 'surrogatepass'),
                                     text.encode('utf-8', 'surrogatepass'))
                    self.assertEqual(hash(result), hash(text))
                    if any(0xd800 <= ord(ch) <= 0xdfff for ch in text):
                        self.assertRaises(UnicodeEncodeError, result.encode)
                    # Materialization verifies the stored width and count too.
                    _testcapi.unicode_materialize_fsr(result)
                    self.assertEqual(list(result), list(text))

    def test_json_document_end_offsets(self):
        import json
        decoder = json.JSONDecoder()
        text = '日😀\udcff' * 20
        document = json.dumps([text], ensure_ascii=False)
        for prefix in ('', '日😀', 'é' * 100):
            for suffix in ('', ' \n', '😀' * 100, '\udcff日'):
                for factory in (self.make_string, make_fsr, Str):
                    value = factory(prefix + document + suffix)
                    self.assertEqual(decoder.raw_decode(value, len(prefix)),
                                     ([text], len(prefix) + len(document)))
        with self.assertRaises(json.JSONDecodeError) as caught:
            json.loads(document + '😀')
        self.assertEqual(caught.exception.pos, len(document))

    @support.nomemtest
    def test_json_utf8_allocation_failures(self):
        import json
        import _json
        for factory in (self.make_string, make_fsr, Str):
            value = factory('é日😀\udcff\0"\\')
            document = factory(json.dumps(str(value), ensure_ascii=False))
            for fn, args, expected in (
                (_json.encode_basestring, (value,),
                 json.encoder.py_encode_basestring(value)),
                (_json.encode_basestring_ascii, (value,),
                 json.encoder.py_encode_basestring_ascii(value)),
                (_json.scanstring, (document, 1), (str(value), len(document))),
            ):
                failures = successes = 0
                for fail_at in range(20):
                    try:
                        with support.inject_memory_error_cm(fail_at):
                            result = fn(*args)
                    except MemoryError:
                        failures += 1
                    else:
                        successes += 1
                        self.assertEqual(result, expected)
                self.assertGreater(failures, 0)
                self.assertGreater(successes, 0)
                self.assertEqual(fn(*args), expected)

    def test_json_escape_boundaries(self):
        import json
        _json = import_helper.import_module('_json')
        text = (''.join(map(chr, range(32))) + '"\\' +
                '\x7f\x80\u07ff\u0800\ud7ff\ud800\udfff\ue000\uffff'
                '\U00010000\U0010ffff')
        for repeat in (1, 31):
            value = self.make_string(text * repeat)
            for ascii_only, encode, reference in (
                (False, _json.encode_basestring,
                 json.encoder.py_encode_basestring),
                (True, _json.encode_basestring_ascii,
                 json.encoder.py_encode_basestring_ascii),
            ):
                with self.subTest(repeat=repeat, ascii_only=ascii_only):
                    expected = reference(text * repeat)
                    self.assertEqual(encode(value), expected)
                    self.assertEqual(
                        json.dumps([value, value], ensure_ascii=ascii_only),
                        '[' + expected + ', ' + expected + ']')
                    self.assertEqual(_testcapi.unicode_storage(value)[3], 0)

    def test_json_hooks_without_fsr(self):
        import json
        _json = import_helper.import_module('_json')
        for factory in (self.make_string, Str):
            value = factory('{"日":[12,1.5,NaN],"😀":"\udcff"}')
            before = _testcapi.unicode_storage(value)
            decoder = json.JSONDecoder(parse_int=str, parse_float=str,
                                       parse_constant=str,
                                       object_pairs_hook=tuple,
                                       array_hook=tuple)
            self.assertEqual(_json.make_scanner(decoder)(value, 0),
                             ((("日", ("12", "1.5", "NaN")),
                               ("😀", "\udcff")), len(value)))
            self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_json_character_offsets(self):
        import json
        _json = import_helper.import_module('_json')
        scanner = _json.make_scanner(json.JSONDecoder())
        for document, position in (
            ('["日😀",]', 5),
            ('{"日😀":0,}', 7),
            ('["日😀",?]', 6),
        ):
            value = self.make_string(document)
            before = _testcapi.unicode_storage(value)
            try:
                scanner(value, 0)
            except json.JSONDecodeError as exc:
                self.assertEqual(exc.pos, position)
                self.assertIs(exc.doc, value)
            except StopIteration as exc:
                self.assertEqual(exc.value, position)
            else:
                self.fail('invalid JSON accepted')
            self.assertEqual(_testcapi.unicode_storage(value)[:3], before[:3])
        value = self.make_string('日😀"a\\n語"tail')
        before = _testcapi.unicode_storage(value)
        self.assertEqual(_json.scanstring(value, 3), ('a\n語', 8))
        self.assertEqual(_testcapi.unicode_storage(value)[:3], before[:3])

    def test_json_invalid_escape_offsets(self):
        import json
        _json = import_helper.import_module('_json')
        for document, message, position in (
            ('"日\\u12語4"', 'Invalid \\uXXXX escape', 3),
            ('"日\\ud800\\u日"', 'Invalid \\uXXXX escape', 9),
            ('"日\n"', 'Invalid control character at', 2),
            ('"日\\q"', 'Invalid \\escape', 2),
            ('日😀', 'Unterminated string starting at', 0),
        ):
            with self.subTest(document=ascii(document)):
                value = self.make_string(document)
                before = _testcapi.unicode_storage(value)
                with self.assertRaises(json.JSONDecodeError) as caught:
                    _json.scanstring(value, 1)
                self.assertEqual(caught.exception.msg, message)
                self.assertEqual(caught.exception.pos, position)
                self.assertEqual(_testcapi.unicode_storage(value)[:3], before[:3])

    @unittest.skipIf(_testinternalcapi is None, 'need _testinternalcapi')
    def test_next_cursor(self):
        for text in ('', 'ascii', 'a\0é日😀\ud800\udcffz'):
            for factory in (self.make_string, Str):
                value = factory(text)
                before = _testcapi.unicode_storage(value)
                pos = 0
                for ch in text:
                    saved = pos
                    result, pos = _testinternalcapi.unicode_next(value, pos)
                    self.assertEqual(result, ord(ch))
                    self.assertEqual(_testinternalcapi.unicode_next(value, saved),
                                     (result, pos))
                self.assertEqual(_testinternalcapi.unicode_next(value, pos),
                                 (None, pos))
                self.assertEqual(_testcapi.unicode_storage(value), before)
        value = self.make_string('日😀\udcff')
        self.assertEqual(_testinternalcapi.unicode_next(value, 0), (ord('日'), 3))
        self.assertEqual(_testinternalcapi.unicode_next(value, 3, True),
                         (ord('😀'), 7))
        self.assertEqual(_testinternalcapi.unicode_next(value, 7), (0xdcff, 10))
        self.assertEqual(_testinternalcapi.unicode_next(value, 10), (None, 10))

    @unittest.skipIf(_testinternalcapi is None, 'need _testinternalcapi')
    def test_utf8_view(self):
        for text in ('', 'ascii', 'é日😀\0\ud800\udcff'):
            for factory in (self.make_string, Str):
                value = factory(text)
                before = _testcapi.unicode_storage(value)
                data, borrowed = _testinternalcapi.unicode_utf8_view(value)
                self.assertEqual(data, text.encode('utf-8', 'surrogatepass'))
                self.assertTrue(borrowed)
                self.assertEqual(_testcapi.unicode_storage(value), before)
                self.assertEqual(_testinternalcapi.unicode_utf8_view(value, True),
                                 (data, borrowed))

    @unittest.skipIf(_testinternalcapi is None, 'need _testinternalcapi')
    def test_utf8_view_writable_fsr(self):
        for ch in (ord('é'), ord('日'), ord('😀'), 0xd800):
            value = _testcapi.unicode_new(3, ch)
            before = _testcapi.unicode_storage(value)
            data, borrowed = _testinternalcapi.unicode_utf8_view(value)
            self.assertEqual(data, (chr(ch) * 3).encode('utf-8', 'surrogatepass'))
            self.assertFalse(borrowed)
            self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_codec_handlers_without_fsr(self):
        import codecs
        for handler in (codecs.namereplace_errors,
                        codecs.xmlcharrefreplace_errors,
                        codecs.backslashreplace_errors,
                        codecs.lookup_error('surrogatepass'),
                        codecs.lookup_error('surrogateescape')):
            for factory in (self.make_string, Str):
                value = factory('日😀\udc80\udcffz')
                before = _testcapi.unicode_storage(value)
                error = UnicodeEncodeError('utf-8', value, 2, 4, 'test')
                expected = handler(UnicodeEncodeError(
                    'utf-8', Str('日😀\udc80\udcffz'), 2, 4, 'test'))
                self.assertEqual(handler(error), expected)
                self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_csv_without_fsr(self):
        import csv
        import io
        for factory in (self.make_string, Str):
            for text in ('日😀', '日,"😀', '日\n😀', '日\0\udcff'):
                value = factory(text)
                ending = factory('終\r\n')
                before = [_testcapi.unicode_storage(v) for v in (value, ending)]
                output = io.StringIO()
                csv.writer(output, lineterminator=ending).writerow([value])
                expected = ('"' + text.replace('"', '""') + '"'
                            if any(c in text for c in ',"\n') else text)
                self.assertEqual(output.getvalue(), expected + ending)
                line = factory(expected + '\r\n')
                line_before = _testcapi.unicode_storage(line)
                self.assertEqual(list(csv.reader([line])), [[text]])
                self.assertEqual(_testcapi.unicode_storage(line), line_before)
                after = [_testcapi.unicode_storage(v) for v in (value, ending)]
                self.assertEqual(after[0][:3], before[0][:3])
                self.assertEqual(after[1][:3], before[1][:3])

    def test_pickle_and_strftime_without_fsr(self):
        import pickle
        import time
        value = self.make_string('日😀\0\n\r\\\x1a\ud800\udcff')
        self.assertEqual(pickle.loads(pickle.dumps(value, protocol=0)), value)
        self.assertEqual(_testcapi.unicode_storage(value)[3], 0)
        for factory in (self.make_string, Str):
            value = factory('日%Y😀\0%m\udcff%%')
            before = _testcapi.unicode_storage(value)
            self.assertEqual(time.strftime(value, (2026, 9, 20, 1, 2, 3, 6, 263, 0)),
                             '日2026😀\0' '09\udcff%')
            self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_encoding_map_without_fsr(self):
        import codecs
        for first, last in (('\0', '日'), ('X', '日'), ('\0', '😀')):
            for factory in (self.make_string, Str):
                table = factory(first + ''.join(map(chr, range(1, 255))) + last)
                before = _testcapi.unicode_storage(table)
                mapping = codecs.charmap_build(table)
                self.assertEqual(codecs.charmap_encode(last, 'strict', mapping),
                                 (b'\xff', 1))
                self.assertEqual(_testcapi.unicode_storage(table), before)

    def test_expat_encoding_table_without_fsr(self):
        import codecs
        expat = import_helper.import_module('pyexpat')
        table = self.make_string(''.join(map(chr, range(128))) + '日' +
                                 ''.join(map(chr, range(129, 256))))
        def decode(data, errors='strict'):
            self.assertEqual(bytes(data), bytes(range(256)))
            return table, 256
        def search(name):
            if name == 'test_utf8_cursor_expat':
                return codecs.CodecInfo(name=name, encode=codecs.latin_1_encode,
                                        decode=decode)
        codecs.register(search)
        try:
            parser = expat.ParserCreate('test_utf8_cursor_expat')
            output = []
            parser.CharacterDataHandler = output.append
            parser.Parse(b'<x>\x80</x>', True)
            self.assertEqual(output, ['日'])
            self.assertEqual(_testcapi.unicode_storage(table)[3], 0)
        finally:
            codecs.unregister(search)

    def test_normalization_without_fsr(self):
        ud = import_helper.import_module('unicodedata')
        for database in (ud, ud.ucd_3_2_0):
            for text in ('日😀', 'a\u0315\u0300', '\uac01', '\ufdfa',
                         'x\ud800\udcff'):
                for form in ('NFC', 'NFD', 'NFKC', 'NFKD'):
                    expected = database.normalize(form, text)
                    for factory in (self.make_string, Str):
                        value = factory(text)
                        before = _testcapi.unicode_storage(value)
                        self.assertEqual(database.normalize(form, value), expected)
                        self.assertEqual(database.is_normalized(form, value),
                                         expected == text)
                        self.assertEqual(_testcapi.unicode_storage(value), before)
        for text, category in (('日', 'Lo'), ('😀', 'So'), ('\udcff', 'Cs')):
            value = self.make_string(text)
            self.assertEqual(ud.category(value), category)
            self.assertEqual(_testcapi.unicode_storage(value)[3], 0)

    def test_graphemes_without_fsr(self):
        ud = import_helper.import_module('unicodedata')
        pieces = ['a\u0301', '🇯🇵', '👩\u200d💻', '\r\n', '\udcff']
        for factory in (self.make_string, Str):
            value = factory(''.join(pieces))
            before = _testcapi.unicode_storage(value)
            self.assertEqual(list(map(str, ud.iter_graphemes(value))), pieces)
            self.assertEqual(list(map(str, ud.iter_graphemes(value, 2, -1))),
                             pieces[1:-1])
            self.assertEqual(list(ud.iter_graphemes(value, PY_SSIZE_T_MAX)), [])
            self.assertEqual(_testcapi.unicode_storage(value)[:3], before[:3])
        value = self.make_string(''.join(pieces))
        iterator = ud.iter_graphemes(value)
        self.assertEqual(str(next(iterator)), pieces[0])
        _testcapi.unicode_materialize_fsr(value)
        self.assertEqual(list(map(str, iterator)), pieces[1:])

    def test_decimal_input_without_fsr(self):
        decimal = import_helper.import_module('_decimal')
        for factory in (self.make_string, Str):
            for text, expected in (('\u2003１２_٣.٥\u2002', '123.5'),
                                   ('１２_ ', '12'), ('_１２_', '12')):
                value = factory(text)
                before = _testcapi.unicode_storage(value)
                self.assertEqual(decimal.Decimal(value), decimal.Decimal(expected))
                self.assertEqual(_testcapi.unicode_storage(value), before)
            for text in ('１２ _ ', '１２\u2003_', '１２\0', '１２\udcff'):
                value = factory(text)
                before = _testcapi.unicode_storage(value)
                with self.assertRaises(decimal.InvalidOperation):
                    decimal.Decimal(value)
                self.assertEqual(_testcapi.unicode_storage(value), before)
            value = factory('１２.٥')
            before = _testcapi.unicode_storage(value)
            self.assertEqual(decimal.Context().create_decimal(value),
                             decimal.Decimal('12.5'))
            self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_lazy_fsr(self):
        for text in ('café', '日本語', 'a😀b', 'x\0é', 'a\ud800\udcffb',
                     '\ud800\udc00'):
            with self.subTest(text=ascii(text)):
                value = self.make_string(text)
                before = _testcapi.unicode_storage(value)
                self.assertEqual(before[:4], (1, 1, int(any(
                    0xd800 <= ord(c) <= 0xdfff for c in text)), 0))
                self.assertEqual(before[4], len(text.encode('utf-8', 'surrogatepass')))
                size = value.__sizeof__()
                self.assertEqual(value[1], text[1])
                self.assertEqual(_testcapi.unicode_storage(value)[3], 1)
                self.assertGreater(value.__sizeof__(), size)
                size = value.__sizeof__()
                self.assertEqual(value[-1], text[-1])
                self.assertEqual(value.__sizeof__(), size)

    def test_native_operations(self):
        for text in ('café', '日本語', 'a😀b', 'x\0é', '\ud800\udc00'):
            with self.subTest(text=ascii(text)):
                value = self.make_string(text)
                other = self.make_string(text)
                self.assertEqual(len(value), len(text))
                self.assertEqual(hash(value), hash(other))
                self.assertEqual(value, other)
                self.assertFalse(value < other)
                self.assertEqual(list(value), list(text))
                self.assertEqual([c for c in value], list(text))
                self.assertEqual(value + other, text + text)
                self.assertEqual({value: 42}[other], 42)
                self.assertEqual(_testcapi.unicode_storage(value)[3], 0)
                self.assertEqual(_testcapi.unicode_storage(other)[3], 0)

    def test_surrogate_boundaries(self):
        high = self.make_string('a\ud800')
        low = self.make_string('\udc00b')
        combined = high + low
        self.assertEqual(len(combined), 4)
        self.assertEqual(combined.encode('utf-8', 'surrogatepass'),
                         b'a\xed\xa0\x80\xed\xb0\x80b')
        self.assertRaises(UnicodeEncodeError, combined.encode, 'utf-8')
        self.assertRaises(UnicodeEncodeError, _testcapi.unicode_asutf8, combined, 0)
        raw = b'a\x80\xffb'
        value = raw.decode('utf-8', 'surrogateescape')
        self.assertEqual(_testcapi.unicode_storage(value)[2], 1)
        self.assertEqual(value.encode('utf-8', 'surrogateescape'), raw)

    def test_decoder_native_outputs(self):
        text = '日😀\udcff'
        cases = [(encoding, text.encode(encoding, 'surrogatepass'),
                  'surrogatepass', text)
                 for encoding in ('utf-8', 'utf-7', 'utf-16-le', 'utf-16-be',
                                  'utf-32-le', 'utf-32-be', 'unicode_escape',
                                  'raw_unicode_escape')]
        cases.extend((
            ('ascii', b'x\xff', 'surrogateescape', 'x\udcff'),
            ('utf-8', b'\xe6\x97\xa5\xff', 'replace', '日\ufffd'),
            ('euc_jis_2004', b'\xa4\xf7', 'strict', 'か\u309a'),
        ))
        for encoding, raw, errors, expected in cases:
            with self.subTest(encoding=encoding, errors=errors):
                result = raw.decode(encoding, errors)
                self.assertEqual(result, expected)
                state = _testcapi.unicode_storage(result)
                self.assertEqual((state[0], state[3]), (1, 0))
                self.assertEqual(state[2], int(any(
                    0xd800 <= ord(ch) <= 0xdfff for ch in expected)))

    def test_count_utf8(self):
        for text in ('', 'aaaa', 'ééaé', '日本日本語', '😀a😀',
                     'a\0日本\0', '\ud800\udc00\ud800', 'a\udcffb'):
            chars = list(text)
            for needle in ('', 'a', 'é', '日本', '😀', '\0', '\ud800',
                           '\ud800\udc00', '\udcff'):
                for start, end in ((0, sys.maxsize), (-4, -1), (1, 3),
                                   (0, 0), (50, 60), (3, 1), (-50, 50)):
                    with self.subTest(text=ascii(text), needle=ascii(needle),
                                      start=start, end=end):
                        value = self.make_string(text)
                        sub = self.make_string(needle)
                        before = [_testcapi.unicode_storage(s) for s in (value, sub)]
                        part = chars[start:end]
                        pattern = list(needle)
                        expected = 0
                        if not pattern:
                            expected = (len(part) + 1 if start <= len(chars)
                                        and max(start, 0) <= end else 0)
                            if start < 0 or end < 0:
                                lo, hi, _ = slice(start, end).indices(len(chars))
                                expected = max(hi - lo + 1, 0)
                        else:
                            pos = 0
                            while pos <= len(part) - len(pattern):
                                if part[pos:pos + len(pattern)] == pattern:
                                    expected += 1
                                    pos += len(pattern)
                                else:
                                    pos += 1
                        self.assertEqual(value.count(sub, start, end), expected)
                        after = [_testcapi.unicode_storage(s) for s in (value, sub)]
                        # Bounded operations may materialize the source FSR.
                        self.assertEqual(after[0][:3], before[0][:3])
                        self.assertEqual(after[1], before[1])

    def test_replace_utf8(self):
        cases = (
            ('日本日本語', '日本', '😀', '😀😀語'),
            ('ééé', 'éé', '日本', '日本é'),
            ('a😀b', '', '日', '日a日😀日b日'),
            ('a\0日\0', '\0', '😀', 'a😀日😀'),
            ('\ud800\udc00', '\ud800', '', '\udc00'),
            ('\ud800x', 'x', '\udc00', '\ud800\udc00'),
            ('a\udcffb', '\udcff', 'x', 'axb'),
            ('a😀a', '😀', '', 'aa'),
            ('日本', '日本', 'é', 'é'),
            ('😀', '😀', '', ''),
            ('日本', 'missing', '😀', '日本'),
            ('', '', '日本', '日本'),
        )
        for text, old, new, expected in cases:
            for limit in (-1, 0, 1, 2, sys.maxsize):
                with self.subTest(text=ascii(text), old=ascii(old), limit=limit):
                    value, sub, replacement = map(self.make_string, (text, old, new))
                    operands = (value, sub, replacement)
                    before = [_testcapi.unicode_storage(s) for s in operands]
                    # Also exercise noncompact UTF-8 input.
                    reference = Str(text).replace(old, new, limit)
                    result = value.replace(sub, replacement, limit)
                    self.assertEqual(result, reference)
                    if limit < 0:
                        self.assertEqual(result, expected)
                    self.assertEqual([_testcapi.unicode_storage(s) for s in operands], before)
                    state = _testcapi.unicode_storage(result)
                    if state[0]:
                        self.assertEqual(state[2], any(
                            0xd800 <= ord(ch) <= 0xdfff for ch in result))
                        if len(result) > 1:
                            self.assertEqual(state[3], 0)
                    self.assertEqual(result.encode('utf-8', 'surrogatepass'),
                                     reference.encode('utf-8', 'surrogatepass'))

    def test_count_replace_mixed_storage(self):
        for ch in (0xe9, 0x65e5, 0xd800, 0x1f600):
            legacy = _testcapi.unicode_new(4, ch)
            compact = self.make_string(chr(ch) * 4)
            for value in (legacy, compact):
                for old in (legacy, compact):
                    self.assertEqual(value.count(old), 1)
                    self.assertEqual(value.replace(old, '日本'), '日本')
                    self.assertEqual(value.replace(old, legacy), compact)

    def test_utf8_search_bounds(self):
        for text in ('', 'abcabc', 'é日本😀日\0\ud800\udc00日', '\udcff日'):
            for needle in ('', '日', '日本', '😀', '\0', '\ud800',
                           '\ud800\udc00', '\udcff', 'absent'):
                for start, end in ((0, sys.maxsize), (-5, -1), (1, 4),
                                   (0, 0), (50, 60), (3, 1), (-50, 50)):
                    value, sub = map(self.make_string, (text, needle))
                    before = [_testcapi.unicode_storage(x) for x in (value, sub)]
                    for method in ('find', 'rfind', 'startswith', 'endswith'):
                        with self.subTest(method=method, text=ascii(text),
                                          needle=ascii(needle), start=start, end=end):
                            self.assertEqual(getattr(value, method)(sub, start, end),
                                             getattr(Str(text), method)(Str(needle), start, end))
                    self.assertEqual(sub in value, Str(needle) in Str(text))
                    after = [_testcapi.unicode_storage(x) for x in (value, sub)]
                    # A non-default range may materialize the UTF-8 source.
                    self.assertEqual(after[0][:3], before[0][:3])
                    self.assertEqual(after[1], before[1])

    def test_cached_bounded_operations(self):
        bounds = (-20, -3, -1, 0, 1, 3, 20, sys.maxsize)
        for text in ('aééz', 'a日本z', 'a😀😀z', 'a\0\ud800\udcffz'):
            chars = list(text)
            for factory in (self.make_string, Str):
                value = factory(text)
                _testcapi.unicode_materialize_fsr(value)
                before = _testcapi.unicode_storage(value)
                for start in bounds:
                    for end in bounds:
                        with self.subTest(text=ascii(text), factory=factory,
                                          start=start, end=end):
                            self.assertEqual(value[start:end],
                                             ''.join(chars[start:end]))
                            lo = max(len(chars) + start, 0) if start < 0 else start
                            hi = (max(len(chars) + end, 0) if end < 0
                                  else min(end, len(chars)))
                            for text_sub in ('', 'a', text[1:3], 'z', '\0',
                                             '\ud800', '😀', 'missing'):
                                sub = self.make_string(text_sub)
                                sub_before = _testcapi.unicode_storage(sub)
                                pattern = list(text_sub)
                                fits = lo <= hi and len(pattern) <= hi - lo
                                self.assertEqual(value.startswith(sub, start, end),
                                    fits and chars[lo:lo + len(pattern)] == pattern)
                                self.assertEqual(value.endswith(sub, start, end),
                                    fits and chars[hi - len(pattern):hi] == pattern)
                                matches = [i for i in range(lo, hi - len(pattern) + 1)
                                           if chars[i:i + len(pattern)] == pattern]
                                self.assertEqual(value.find(sub, start, end),
                                                 matches[0] if matches else -1)
                                self.assertEqual(value.rfind(sub, start, end),
                                                 matches[-1] if matches else -1)
                                self.assertEqual(_testcapi.unicode_storage(sub),
                                                 sub_before)
                self.assertEqual(_testcapi.unicode_storage(value), before)

    def test_uncached_bounded_operations_materialize_fsr(self):
        value = self.make_string('a日本z')
        self.assertEqual(_testcapi.unicode_storage(value)[3], 0)
        self.assertEqual(value.find('日本', 1), 1)
        self.assertEqual(_testcapi.unicode_storage(value)[3], 1)

        if _testlimitedcapi is not None:
            from _testlimitedcapi import unicode_findchar
            value = self.make_string('a日本z')
            self.assertEqual(
                unicode_findchar(value, ord('日'), 1, 3, 1), 1)
            self.assertEqual(_testcapi.unicode_storage(value)[3], 1)

        value = self.make_string('a日本z')
        copied, count = _testcapi.unicode_copycharacters(
            '日xxx', 0, value, 1, 2)
        self.assertEqual((copied, count), ('日本\0\0', 2))
        self.assertEqual(_testcapi.unicode_storage(value)[3], 1)

        value = self.make_string('a日本z')
        self.assertEqual(value.count('日本', 1, 3), 1)
        self.assertEqual(_testcapi.unicode_storage(value)[3], 1)

        value = self.make_string('a日本z')
        self.assertTrue(value.startswith('a', 0, len(value)))
        self.assertEqual(_testcapi.unicode_storage(value)[3], 1)

        value = self.make_string('a日本z')
        self.assertEqual(value[1:3], '日本')
        self.assertEqual(_testcapi.unicode_storage(value)[3], 1)

        value = self.make_string('a日本z')
        iterator = iter(value)
        iterator.__setstate__(1)
        self.assertEqual(next(iterator), '日')
        self.assertEqual(_testcapi.unicode_storage(value)[3], 1)

    def test_cached_search_overestimated_width(self):
        for ch in ('a', 'é', '\udcff'):
            needle, _ = _testcapi.unicode_writechar('😀', 0, ord(ch))
            value = self.make_string(ch * 4)
            _testcapi.unicode_materialize_fsr(value)
            self.assertEqual(value.find(needle, 1), 1)
            self.assertEqual(value.rfind(needle, 0, 3), 2)
            self.assertTrue(value.startswith(needle, 1))
            self.assertTrue(value.endswith(needle, 0, 3))
            # A multi-character overestimated needle exercises conversion.
            needle, _ = _testcapi.unicode_writechar('b😀', 1, ord(ch))
            value = self.make_string(('b' + ch) * 2)
            _testcapi.unicode_materialize_fsr(value)
            self.assertEqual(value.find(needle, 1), 2)
            self.assertEqual(value.rfind(needle, 0, 3), 0)

    def test_cached_search_allocation_failure(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            value = b'a\xf0\x9f\x98\x80bcabc'.decode()
            _testcapi.unicode_materialize_fsr(value)
            remove_hooks = _testcapi.remove_mem_hooks
            for operation in (value.find, value.rfind):
                for fail_at in range(5):
                    try:
                        _testcapi.set_nomemory(fail_at, fail_at + 1)
                        operation('bc', 1)
                    except MemoryError:
                        pass
                    finally:
                        remove_hooks()
                    assert operation('bc', 1) == (2 if operation == value.find else 5)
        """))

    def test_unified_operations_mixed_storage(self):
        # Check each operand independently: views may borrow primary storage
        # or own a temporary encoding, including surrogatepass sequences.
        for source_type in (self.make_string, Str):
            for needle_type in (self.make_string, Str):
                for replacement_type in (self.make_string, Str):
                    s = source_type('a日\udcff日\tZ')
                    needle = needle_type('日')
                    replacement = replacement_type('😀')
                    before = [_testcapi.unicode_storage(x)
                              for x in (s, needle, replacement)]
                    self.assertIn(needle, s)
                    self.assertEqual(s.find(needle), 1)
                    self.assertEqual(s.rfind(needle), 3)
                    self.assertEqual(s.count(needle), 2)
                    self.assertTrue(s.startswith(needle, 1))
                    self.assertTrue(s.endswith(needle, 0, 4))
                    self.assertEqual(s.replace(needle, replacement),
                                     'a😀\udcff😀\tZ')
                    self.assertEqual(s.split(needle), ['a', '\udcff', '\tZ'])
                    self.assertEqual(s.rsplit(needle, 1), ['a日\udcff', '\tZ'])
                    self.assertEqual(s.partition(needle), ('a', '日', '\udcff日\tZ'))
                    self.assertEqual(s.rpartition(needle), ('a日\udcff', '日', '\tZ'))
                    self.assertEqual(s.expandtabs(4), 'a日\udcff日    Z')
                    self.assertEqual(s.upper(), 'A日\udcff日\tZ')
                    self.assertEqual(s.lower(), 'a日\udcff日\tz')
                    self.assertEqual(s.title(), 'A日\udcff日\tZ')
                    self.assertEqual(s.capitalize(), 'A日\udcff日\tz')
                    self.assertEqual(s.swapcase(), 'A日\udcff日\tz')
                    self.assertEqual(s.casefold(), 'a日\udcff日\tz')
                    after = [_testcapi.unicode_storage(x)
                             for x in (s, needle, replacement)]
                    self.assertEqual(after[0][:3], before[0][:3])
                    self.assertEqual(after[1:], before[1:])
                    self.assertRaises(UnicodeEncodeError,
                                      _testcapi.unicode_asutf8, s, 0)

    def test_unified_operations_overestimated_width(self):
        # C writes can leave FSR-primary strings with an overestimated kind.
        needle, _ = _testcapi.unicode_writechar('😀', 0, ord('a'))
        self.assertIn(needle, 'abc')
        self.assertEqual('abc'.find(needle), 0)
        self.assertEqual('abc'.count(needle), 1)
        self.assertEqual('abc'.split(needle), ['', 'bc'])
        self.assertEqual('abc'.replace(needle, 'X'), 'Xbc')
        value, _ = _testcapi.unicode_writechar('\t😀', 1, ord('a'))
        self.assertEqual(value.expandtabs(2), '  a')
        self.assertEqual(value.upper(), '\tA')

    def test_copy_operations_overestimated_width(self):
        for text in ('a', 'é', '\udcff'):
            value, _ = _testcapi.unicode_writechar('😀', 0, ord(text))
            for operation in (lambda x: x * 3,
                              lambda x: x.join(['a', 'b']),
                              lambda x: ''.join([x, x]),
                              lambda x: x.center(5, ' '),
                              lambda x: x.strip('a'), repr):
                with self.subTest(text=ascii(text), operation=operation):
                    actual = operation(value)
                    expected = operation(text)
                    self.assertEqual(actual, expected)
                    self.assertEqual(actual.encode('utf-8', 'surrogatepass'),
                                     expected.encode('utf-8', 'surrogatepass'))
                    self.assertEqual(actual.isascii(), expected.isascii())
                    if '\udcff' in actual:
                        self.assertRaises(UnicodeEncodeError, actual.encode)

    def test_compare_storage_combinations(self):
        values = ('', 'a', 'é', '日', '\ud7ff', '\ud800', '\udcff',
                  '\ue000', '😀', '日\0', '日日')
        for a in values:
            for b in values:
                expected = (list(map(ord, a)) > list(map(ord, b))) - (
                    list(map(ord, a)) < list(map(ord, b)))
                for left in (self.make_string(a), Str(a)):
                    for right in (self.make_string(b), Str(b)):
                        self.assertEqual((left > right) - (left < right), expected)

    def test_utf8_view_allocation_failures(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            class Str(str): pass
            source, needle, replacement = map(Str, ('AΣ日\udcff\t日', '日', '😀'))
            operations = (
                lambda: needle in source,
                lambda: source.find(needle), lambda: source.rfind(needle),
                lambda: source.count(needle), lambda: source.startswith(needle),
                lambda: source.endswith(needle),
                lambda: source.replace(needle, replacement),
                lambda: source.split(needle), lambda: source.rsplit(needle),
                lambda: source.partition(needle), lambda: source.rpartition(needle),
                lambda: source.expandtabs(4), source.lower, source.upper,
                source.title, source.capitalize, source.swapcase, source.casefold,
                lambda: repr(source), lambda: source.strip(needle),
                lambda: source.join([source, replacement]),
                lambda: source * 3, lambda: source.center(25, '😀'),
            )
            raw = source.encode('utf-8', 'surrogatepass')
            remove_hooks = _testcapi.remove_mem_hooks
            for operation in operations:
                expected = operation()
                for fail_at in range(12):
                    try:
                        _testcapi.set_nomemory(fail_at, fail_at + 1)
                        operation()
                    except MemoryError:
                        pass
                    finally:
                        remove_hooks()
                    assert source.encode('utf-8', 'surrogatepass') == raw
                    assert operation() == expected
        """))

    def test_utf8_copy_and_scan_methods(self):
        operations = {
            'repr': repr,
            'split': lambda s: s.split('日', 2),
            'rsplit': lambda s: s.rsplit('日', 2),
            'split_ws': lambda s: s.split(None, 2),
            'rsplit_ws': lambda s: s.rsplit(None, 2),
            'split_zero': lambda s: s.split(None, 0),
            'rsplit_zero': lambda s: s.rsplit(None, 0),
            'splitlines': lambda s: s.splitlines(),
            'splitlines_keep': lambda s: s.splitlines(True),
            'partition': lambda s: s.partition('日'),
            'rpartition': lambda s: s.rpartition('日'),
            'strip': lambda s: s.strip(),
            'lstrip': lambda s: s.lstrip(),
            'rstrip': lambda s: s.rstrip(),
            'strip_chars': lambda s: s.strip('日😀\udcff'),
            'removeprefix': lambda s: s.removeprefix('日'),
            'removesuffix': lambda s: s.removesuffix('日'),
            'slice': lambda s: s[1:-1],
            'join': lambda s: s.join([s, '😀', s]),
            'repeat': lambda s: s * 3,
            'ljust': lambda s: s.ljust(30, '😀'),
            'rjust': lambda s: s.rjust(30, '\udcff'),
            'center': lambda s: s.center(30, '日'),
            'zfill': lambda s: s.zfill(30),
            'expandtabs': lambda s: s.expandtabs(4),
        }
        for name in ('islower', 'isupper', 'istitle', 'isspace', 'isalpha',
                     'isalnum', 'isdecimal', 'isdigit', 'isnumeric',
                     'isidentifier', 'isprintable', 'upper', 'lower', 'title',
                     'capitalize', 'swapcase', 'casefold'):
            operations[name] = getattr(str, name)
        for text in ('日日本😀\udcff日', '\u3000é\t日\r\n😀\x85日\u2028\u3000',
                     '\ud800x\udc00', '-日本😀', '+\udcff', 'Éabc\0日', 'éé'):
            for name, operation in operations.items():
                with self.subTest(method=name, text=ascii(text)):
                    value = self.make_string(text)
                    self.assertEqual(operation(value), operation(Str(text)))

    def test_utf8_case_context(self):
        for text in ('AΣ', 'AΣA', 'A\u0345Σ\u0301', 'AΣ\u0345A',
                     'Σ\u0301', 'ßİﬃǅ', '\U00010400\U00010428',
                     'AΣ\udcffΣ\ud800', 'AΣ\0ΣA'):
            for name in ('upper', 'lower', 'title', 'capitalize', 'swapcase',
                         'casefold'):
                with self.subTest(text=ascii(text), method=name):
                    value = self.make_string(text)
                    self.assertEqual(getattr(value, name)(),
                                     getattr(Str(text), name)())
                    self.assertEqual(_testcapi.unicode_storage(value)[3], 0)

    def test_utf8_native_allocation_failures(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            raw = ' 日\t本😀日\n '.encode()
            remove_hooks = _testcapi.remove_mem_hooks
            operations = (
                lambda s: s.split('日'), lambda s: s.rsplit(None, 1),
                lambda s: s.partition('日'), lambda s: s.rpartition('日'),
                lambda s: s.splitlines(), lambda s: s.strip(),
                lambda s: s[1:-1], lambda s: s.join([s, s]),
                lambda s: s * 3, lambda s: s.center(20, '😀'),
                lambda s: s.expandtabs(4), lambda s: s.zfill(20),
                str.upper, str.lower, str.title, str.capitalize,
                str.swapcase, str.casefold,
            )
            for operation in operations:
                for fail_at in range(10):
                    s = raw.decode()
                    before = _testcapi.unicode_storage(s)
                    try:
                        _testcapi.set_nomemory(fail_at, fail_at + 1)
                        operation(s)
                    except MemoryError:
                        pass
                    finally:
                        remove_hooks()
                    assert s.encode() == raw
                    assert _testcapi.unicode_storage(s)[:3] == before[:3]
                    operation(s)
        """))

    def test_utf8_replace_allocation_failure(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            s = '日本日本'.encode().decode()
            old = '日本'.encode().decode()
            new = '😀😀'.encode().decode()
            replace = s.replace
            count = s.count
            remove_hooks = _testcapi.remove_mem_hooks
            try:
                _testcapi.set_nomemory(0, 1)
                n = count(old)
            finally:
                remove_hooks()
            assert n == 2
            failed = False
            try:
                _testcapi.set_nomemory(0, 1)
                replace(old, new)
            except MemoryError:
                failed = True
            finally:
                remove_hooks()
            assert failed
            for value in (s, old, new):
                assert _testcapi.unicode_storage(value)[3] == 0
            assert replace(old, new) == '😀😀😀😀'
        """))

    def test_readonly_writer_preserves_lazy_fsr(self):
        value = self.make_string('日本😀')
        result = '{}'.format(value)
        self.assertEqual(result, value)
        self.assertEqual(_testcapi.unicode_storage(value)[3], 0)
        self.assertEqual(_testcapi.unicode_storage(result)[3], 0)

    @threading_helper.requires_working_threading()
    def test_concurrent_fsr_publication(self):
        value = self.make_string('a日本語😀' * 100)
        self.assertEqual(_testcapi.unicode_storage(value)[3], 0)
        before = value.__sizeof__()

        def read():
            for _ in range(50):
                self.assertTrue(value.isprintable())
                self.assertEqual(value.find('日'), 1)
                self.assertEqual(value.find('日本', 5), 6)
                self.assertTrue(value.startswith('日本', 6))
                self.assertTrue(value.endswith('日本', 0, 8))
                self.assertEqual(value[6:8], '日本')
                _testcapi.unicode_materialize_fsr(value)
                self.assertEqual(value[1], '日')
                self.assertEqual(value[-1], '😀')

        threading_helper.run_concurrently(read, nthreads=8)
        self.assertEqual(value.__sizeof__() - before, 4 * (len(value) + 1))

    @unittest.skipIf(_testinternalcapi is None, 'need _testinternalcapi')
    def test_hash_caches_fsr_utf8(self):
        for ch in (0xa1, 0x100, 0xd800, 0xdcff, 0x10000):
            for pre_cached in (False, True):
                if pre_cached and 0xd800 <= ch <= 0xdfff:
                    continue
                with self.subTest(ch=ch, pre_cached=pre_cached):
                    value = _testcapi.unicode_new(3, ch)
                    expected = chr(ch) * 3
                    encoded = expected.encode('utf-8', 'surrogatepass')
                    if pre_cached:
                        _testcapi.unicode_asutf8(value, 0)
                    before = value.__sizeof__()
                    self.assertEqual(hash(value), hash(expected))
                    size = value.__sizeof__()
                    self.assertEqual(size - before,
                                     0 if pre_cached else len(encoded) + 1)
                    self.assertEqual(_testinternalcapi.unicode_utf8_view(value),
                                     (encoded, True))
                    self.assertEqual(hash(value), hash(expected))
                    if 0xd800 <= ch <= 0xdfff:
                        for _ in range(2):
                            with self.assertRaises(UnicodeEncodeError):
                                _testcapi.unicode_asutf8(value, 0)
                            with self.assertRaises(UnicodeEncodeError):
                                value.encode('utf-8')
                        self.assertEqual(value.encode('utf-8', 'surrogatepass'),
                                         encoded)
                        self.assertEqual(value.encode('utf-8', 'ignore'), b'')
                    else:
                        self.assertEqual(_testcapi.unicode_asutf8(value, len(encoded) + 1),
                                         encoded + b'\0')
                    self.assertEqual(value.__sizeof__(), size)
                    self.assertEqual(value, expected)

    @unittest.skipIf(_testinternalcapi is None, 'need _testinternalcapi')
    def test_hash_caches_writable_fsr_utf8(self):
        for ch in (ord('a'), ord('é'), 0xd800):
            value, _ = _testcapi.unicode_writechar('😀', 0, ch)
            expected = chr(ch)
            encoded = expected.encode('utf-8', 'surrogatepass')
            self.assertEqual(hash(value), hash(expected))
            self.assertEqual(_testinternalcapi.unicode_utf8_view(value),
                             (encoded, True))
            if ch == 0xd800:
                with self.assertRaises(UnicodeEncodeError):
                    _testcapi.unicode_asutf8(value, 0)
            else:
                self.assertEqual(_testcapi.unicode_asutf8(value, len(encoded) + 1),
                                 encoded + b'\0')

    def test_hash_utf8_cache_allocation_failure(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            import _testinternalcapi
            import sys
            remove_hooks = _testcapi.remove_mem_hooks
            for fail_at in (0, 1):
                value = _testcapi.unicode_new(3, 0xd800)
                before = value.__sizeof__()
                failed = False
                try:
                    _testcapi.set_nomemory(fail_at, fail_at + 1)
                    hash(value)
                except MemoryError:
                    failed = True
                finally:
                    remove_hooks()
                assert failed
                assert value.__sizeof__() == before
                assert hash(value) == hash('\ud800' * 3)
                assert _testinternalcapi.unicode_utf8_view(value) == (
                    b'\xed\xa0\x80' * 3, True)
        """))

    def test_legacy_fsr_equality(self):
        for ch in (0xa1, 0x100, 0xd800, 0x10000):
            with self.subTest(ch=ch):
                legacy = _testcapi.unicode_new(3, ch)
                compact = self.make_string(chr(ch) * 3)
                self.assertEqual(_testcapi.unicode_storage(legacy)[0], 0)
                self.assertEqual(legacy, compact)
                self.assertEqual(hash(legacy), hash(compact))
                self.assertEqual({legacy: 42}[compact], 42)
                self.assertEqual(legacy + compact, compact + legacy)

    def test_operation_allocation_failures(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            operations = (str.upper, str.lower, str.strip, str.__repr__)
            raw = ' a日本😀z '.encode()
            remove_hooks = _testcapi.remove_mem_hooks
            for operation in operations:
                s = raw.decode()
                failed = False
                try:
                    _testcapi.set_nomemory(0, 1)
                    operation(s)
                except MemoryError:
                    failed = True
                finally:
                    remove_hooks()
                assert failed
                assert _testcapi.unicode_storage(s)[3] == 0
                assert s.encode() == raw
                operation(s)
                assert _testcapi.unicode_storage(s)[3] == 0
        """))

    def test_fsr_failure_retry(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            s = b'caf\xc3\xa9'.decode()
            failed = False
            materialize = _testcapi.unicode_getfsrview
            remove_hooks = _testcapi.remove_mem_hooks
            try:
                _testcapi.set_nomemory(0, 1)
                materialize(s)
            except MemoryError:
                failed = True
            finally:
                remove_hooks()
            assert failed
            assert _testcapi.unicode_storage(s)[3] == 0
            view = materialize(s)
            _testcapi.unicode_view_release(view)
            assert _testcapi.unicode_storage(s)[3] == 1
            assert s[3] == 'é'
        """))


class CAPITest(unittest.TestCase):

    def _test_check(self, check, *, exact):
        # Test PyUnicode_Check()
        self.assertTrue(check(''))
        self.assertTrue(check('abc'))
        self.assertEqual(check(Str('abc')), 0 if exact else 1)
        self.assertFalse(check(StrLike('abc')))

        self.assertFalse(check(b'abc'))
        self.assertFalse(check(3))
        self.assertFalse(check([]))
        self.assertFalse(check(object()))

        # CRASHES check(NULL)

    def test_check(self):
        # Test PyUnicode_Check()
        self._test_check(_testlimitedcapi.unicode_check, exact=False)

    def test_checkexact(self):
        # Test PyUnicode_CheckExact()
        self._test_check(_testlimitedcapi.unicode_checkexact, exact=True)

    def assert_is_mutable(self, result, refcnt):
        # Check that result is a "mutable" Unicode string
        self.assertEqual(refcnt, 1)
        self.assertFalse(sys._is_immortal(result))

    def assert_is_empty_singleton(self, result):
        # Check that result is the empty string singleton
        self.assertEqual(result, '')
        self.assertTrue(sys._is_immortal(result))

    def test_new(self):
        """Test PyUnicode_New()"""
        _unicode_new = _testcapi.unicode_new

        def new(size, maxchar):
            result = _unicode_new(size, maxchar)
            if size != 0:
                self.assert_is_mutable(result, sys.getrefcount(result))
            else:
                self.assert_is_empty_singleton(result)
            return result

        for maxchar in 0, 0x61, 0xa1, 0x4f60, 0x1f600, 0x10ffff:
            self.assertEqual(new(0, maxchar), '')
            self.assertEqual(new(5, maxchar), chr(maxchar)*5)
            self.assertRaises(MemoryError, new, PY_SSIZE_T_MAX, maxchar)
        self.assertEqual(new(0, INVALID_CHAR), '')
        self.assertRaises(MemoryError, new, PY_SSIZE_T_MAX//2, 0x4f60)
        self.assertRaises(MemoryError, new, PY_SSIZE_T_MAX//2+1, 0x4f60)
        self.assertRaises(MemoryError, new, PY_SSIZE_T_MAX//2, 0x1f600)
        self.assertRaises(MemoryError, new, PY_SSIZE_T_MAX//2+1, 0x1f600)
        self.assertRaises(MemoryError, new, PY_SSIZE_T_MAX//4, 0x1f600)
        self.assertRaises(MemoryError, new, PY_SSIZE_T_MAX//4+1, 0x1f600)
        self.assertRaises(SystemError, new, 5, INVALID_CHAR)
        self.assertRaises(SystemError, new, -1, 0)
        self.assertRaises(SystemError, new, PY_SSIZE_T_MIN, 0)

    def test_fill(self):
        """Test PyUnicode_Fill()"""
        fill = _testcapi.unicode_fill

        strings = [
            # all strings have exactly 5 characters
            'abcde', '\xa1\xa2\xa3\xa4\xa5',
            '\u4f60\u597d\u4e16\u754c\uff01',
            '\U0001f600\U0001f601\U0001f602\U0001f603\U0001f604'
        ]
        chars = [0x78, 0xa9, 0x20ac, 0x1f638]

        for idx, fill_char in enumerate(chars):
            # wide -> narrow: exceed maxchar limitation
            for to in strings[:idx]:
                self.assertRaises(ValueError, fill, to, 0, 0, fill_char)
            for to in strings[idx:]:
                for start in [*range(7), PY_SSIZE_T_MAX]:
                    for length in [*range(-1, 7 - start), PY_SSIZE_T_MIN, PY_SSIZE_T_MAX]:
                        filled = max(min(length, 5 - start), 0)
                        if filled == 5 and to != strings[idx]:
                            # narrow -> wide
                            # Tests omitted since this creates invalid strings.
                            continue
                        expected = to[:start] + chr(fill_char) * filled + to[start + filled:]
                        self.assertEqual(fill(to, start, length, fill_char),
                                        (expected, filled))

        # A string with 2 references cannot be modified
        with self.assertRaisesRegex(SystemError, USED_STR_ERROR):
            fill('abc', 0, 3, ord('x'), incref=True)

        s = strings[0]
        self.assertRaises(IndexError, fill, s, -1, 0, 0x78)
        self.assertRaises(IndexError, fill, s, PY_SSIZE_T_MIN, 0, 0x78)
        self.assertRaises(ValueError, fill, s, 0, 0, INVALID_CHAR)
        self.assertRaises(SystemError, fill, b'abc', 0, 0, 0x78)
        self.assertRaises(SystemError, fill, [], 0, 0, 0x78)
        # CRASHES fill(s, 0, NULL, 0, 0)
        # CRASHES fill(NULL, 0, 0, 0x78)
        # TODO: Test PyUnicode_Fill() with non-modifiable unicode.

    def _test_writechar(self, writechar, *, check):
        strings = [
            # one string for every kind
            'abc', '\xa1\xa2\xa3', '\u4f60\u597d\u4e16',
            '\U0001f600\U0001f601\U0001f602'
        ]
        # one character for every kind + out of range code
        chars = [0x78, 0xa9, 0x20ac, 0x1f638, INVALID_CHAR]
        for i, s in enumerate(strings):
            for j, c in enumerate(chars):
                if j <= i:
                    self.assertEqual(writechar(s, 1, c),
                                     (s[:1] + chr(c) + s[2:], 0))
                elif check:
                    self.assertRaises(ValueError, writechar, s, 1, c)

        if check:
            self.assertRaises(IndexError, writechar, 'abc', 3, 0x78)
            self.assertRaises(IndexError, writechar, 'abc', -1, 0x78)
            self.assertRaises(IndexError, writechar, 'abc', PY_SSIZE_T_MAX, 0x78)
            self.assertRaises(IndexError, writechar, 'abc', PY_SSIZE_T_MIN, 0x78)
            self.assertRaises(TypeError, writechar, b'abc', 0, 0x78)
            self.assertRaises(TypeError, writechar, [], 0, 0x78)
            # CRASHES writechar(NULL, 0, 0x78)
            # TODO: Test PyUnicode_WriteChar() with non-modifiable and legacy
            # unicode.

    def test_writechar(self):
        """Test PyUnicode_WriteChar()"""
        writechar = _testcapi.unicode_writechar
        self._test_writechar(writechar, check=True)
        # The limited API cannot allocate a PyUnicode_New() buffer.
        self.assertEqual(_testlimitedcapi.unicode_writechar('abc', 1, ord('x')),
                         ('axc', 0))

        # A string with 2 references cannot be modified
        with self.assertRaisesRegex(SystemError, USED_STR_ERROR):
            writechar('abc', 1, ord('x'), incref=True)

    def test_write_macro(self):
        """Test PyUnicode_WRITE()"""
        self._test_writechar(_testcapi.unicode_write, check=False)

    def test_resize(self):
        """Test PyUnicode_Resize()"""
        _resize = _testlimitedcapi.unicode_resize
        resize_null = _testlimitedcapi.unicode_resize_null

        def resize(s, length, new=True, compute_hash=False):
            if s is not NULL and isinstance(s, str):
                old_length = len(s)
            else:
                old_length = 0
            result, int_result, refcnt, is_new_obj = _resize(s, length,
                                                             new, compute_hash)
            self.assertEqual(int_result, 0)

            if length == old_length:
                # Return the same object unchanged
                self.assertFalse(is_new_obj)
            elif length == 0:
                # Get the empty Unicode string
                self.assert_is_empty_singleton(result)
                self.assertTrue(is_new_obj)
            elif (not new) or compute_hash:
                # Get a fresh copy
                self.assert_is_mutable(result, refcnt)
                self.assertTrue(is_new_obj)
            else:
                # In-size replace can return the same address, or not.
                # So 'is_new_obj' cannot be tested.
                self.assert_is_mutable(result, refcnt)

            return result

        strings = [
            # all strings have exactly 3 characters
            'abc', '\xa1\xa2\xa3', '\u4f60\u597d\u4e16',
            '\U0001f600\U0001f601\U0001f602'
        ]
        for new in (True, False):
            for compute_hash in (True, False):
                for s in strings:
                    with self.subTest(new=new, compute_hash=compute_hash, s=s):
                        self.assertEqual(resize(s, 3, new, compute_hash),
                                         s)
                        self.assertEqual(resize(s, 2, new, compute_hash),
                                         s[:2])
                        self.assertEqual(resize(s, 4, new, compute_hash),
                                         s + '\0')
                        self.assertEqual(resize(s, 10, new, compute_hash),
                                         s + '\0'*7)
                        self.assertEqual(resize(s, 0, new, compute_hash),
                                         '')

                        with self.assertRaises(MemoryError):
                            resize(s, PY_SSIZE_T_MAX, new, compute_hash)
                        with self.assertRaises(SystemError):
                            resize(s, -1, new, compute_hash)
                        with self.assertRaises(SystemError):
                            resize(s, PY_SSIZE_T_MIN, new, compute_hash)

        self.assertRaises(SystemError, resize, b'abc', 0)
        self.assertRaises(SystemError, resize, [], 0)
        self.assertRaises(SystemError, resize, NULL, 0)
        # TODO: Test PyUnicode_Resize() with non-modifiable and legacy unicode
        # and with NULL as the address.

        # Test PyUnicode_Resize(NULL, length)
        self.assertRaises(SystemError, resize_null, 0)
        self.assertRaises(SystemError, resize_null, 123)

    def test_append(self):
        """Test PyUnicode_Append()"""
        append = _testlimitedcapi.unicode_append

        strings = [
            'abc', '\xa1\xa2\xa3', '\u4f60\u597d\u4e16',
            '\U0001f600\U0001f601\U0001f602'
        ]
        for left in strings:
            left = left[::-1]
            for right in strings:
                expected = left + right
                self.assertEqual(append(left, right), expected)

        self.assertRaises(SystemError, append, 'abc', b'abc')
        self.assertRaises(SystemError, append, b'abc', 'abc')
        self.assertRaises(SystemError, append, b'abc', b'abc')
        self.assertRaises(SystemError, append, 'abc', [])
        self.assertRaises(SystemError, append, [], 'abc')
        self.assertRaises(SystemError, append, [], [])
        self.assertRaises(SystemError, append, NULL, 'abc')
        self.assertRaises(SystemError, append, 'abc', NULL)
        # TODO: Test PyUnicode_Append() with modifiable unicode
        # and with NULL as the address.
        # TODO: Check reference counts.

    def test_appendanddel(self):
        """Test PyUnicode_AppendAndDel()"""
        appendanddel = _testlimitedcapi.unicode_appendanddel

        strings = [
            'abc', '\xa1\xa2\xa3', '\u4f60\u597d\u4e16',
            '\U0001f600\U0001f601\U0001f602'
        ]
        for left in strings:
            left = left[::-1]
            for right in strings:
                self.assertEqual(appendanddel(left, right), left + right)

        self.assertRaises(SystemError, appendanddel, 'abc', b'abc')
        self.assertRaises(SystemError, appendanddel, b'abc', 'abc')
        self.assertRaises(SystemError, appendanddel, b'abc', b'abc')
        self.assertRaises(SystemError, appendanddel, 'abc', [])
        self.assertRaises(SystemError, appendanddel, [], 'abc')
        self.assertRaises(SystemError, appendanddel, [], [])
        self.assertRaises(SystemError, appendanddel, NULL, 'abc')
        self.assertRaises(SystemError, appendanddel, 'abc', NULL)
        # TODO: Test PyUnicode_AppendAndDel() with modifiable unicode
        # and with NULL as the address.
        # TODO: Check reference counts.

    def test_fromstringandsize(self):
        """Test PyUnicode_FromStringAndSize()"""
        fromstringandsize = _testlimitedcapi.unicode_fromstringandsize

        self.assertEqual(fromstringandsize(b'abc'), 'abc')
        self.assertEqual(fromstringandsize(b'abc', 2), 'ab')
        self.assertEqual(fromstringandsize(b'abc\0def'), 'abc\0def')
        self.assertEqual(fromstringandsize(b'\xc2\xa1\xc2\xa2'), '\xa1\xa2')
        self.assertEqual(fromstringandsize(b'\xe4\xbd\xa0'), '\u4f60')
        self.assertEqual(fromstringandsize(b'\xf0\x9f\x98\x80'), '\U0001f600')
        self.assertRaises(UnicodeDecodeError, fromstringandsize, b'\xc2\xa1', 1)
        self.assertRaises(UnicodeDecodeError, fromstringandsize, b'\xa1', 1)
        self.assertEqual(fromstringandsize(b'', 0), '')
        self.assertEqual(fromstringandsize(NULL, 0), '')

        self.assertRaises(MemoryError, fromstringandsize, b'abc', PY_SSIZE_T_MAX)
        self.assertRaises(SystemError, fromstringandsize, b'abc', -1)
        self.assertRaises(SystemError, fromstringandsize, b'abc', PY_SSIZE_T_MIN)
        self.assertRaises(SystemError, fromstringandsize, NULL, -1)
        self.assertRaises(SystemError, fromstringandsize, NULL, PY_SSIZE_T_MIN)
        self.assertRaises(SystemError, fromstringandsize, NULL, 3)
        self.assertRaises(SystemError, fromstringandsize, NULL, PY_SSIZE_T_MAX)

    def test_fromstring(self):
        """Test PyUnicode_FromString()"""
        fromstring = _testlimitedcapi.unicode_fromstring

        self.assertEqual(fromstring(b'abc'), 'abc')
        self.assertEqual(fromstring(b'\xc2\xa1\xc2\xa2'), '\xa1\xa2')
        self.assertEqual(fromstring(b'\xe4\xbd\xa0'), '\u4f60')
        self.assertEqual(fromstring(b'\xf0\x9f\x98\x80'), '\U0001f600')
        self.assertRaises(UnicodeDecodeError, fromstring, b'\xc2')
        self.assertRaises(UnicodeDecodeError, fromstring, b'\xa1')
        self.assertEqual(fromstring(b''), '')

        # CRASHES fromstring(NULL)

    def test_fromkindanddata(self):
        """Test PyUnicode_FromKindAndData()"""
        fromkindanddata = _testcapi.unicode_fromkindanddata

        strings = [
            'abcde', '\xa1\xa2\xa3\xa4\xa5',
            '\u4f60\u597d\u4e16\u754c\uff01',
            '\U0001f600\U0001f601\U0001f602\U0001f603\U0001f604'
        ]
        enc1 = 'latin1'
        for s in strings[:2]:
            self.assertEqual(fromkindanddata(1, s.encode(enc1)), s)
        enc2 = 'utf-16le' if sys.byteorder == 'little' else 'utf-16be'
        for s in strings[:3]:
            self.assertEqual(fromkindanddata(2, s.encode(enc2)), s)
        enc4 = 'utf-32le' if sys.byteorder == 'little' else 'utf-32be'
        for s in strings:
            self.assertEqual(fromkindanddata(4, s.encode(enc4)), s)
        self.assertEqual(fromkindanddata(2, '\U0001f600'.encode(enc2)),
                         '\ud83d\ude00')
        for kind, strings in (
            (1, ('a\0éÿ', 'é' * 100)),
            (2, ('日', '\ud800', 'a\0é日', '\ud800\udc00', '\ud800x\udcff')),
            (4, ('😀', '\udcff', 'a\0é日😀', '\ud800\udc00', '\ud800x\udcff')),
        ):
            for s in strings:
                with self.subTest(kind=kind, s=ascii(s)):
                    data = b''.join(ord(ch).to_bytes(kind, sys.byteorder)
                                    for ch in s)
                    result = fromkindanddata(kind, data)
                    self.assertEqual(result, s)
                    self.assertEqual(_testcapi.unicode_storage(result)[0:2], (1, 1))
                    self.assertEqual(_testcapi.unicode_storage(result)[3:5],
                                     (0, len(s.encode('utf-8', 'surrogatepass'))))
        for value in (0x110000, 0xffffffff):
            for length in (1, 2):
                data = value.to_bytes(4, sys.byteorder) * length
                self.assertRaises(SystemError, fromkindanddata, 4, data)

        for kind in 1, 2, 4:
            self.assertEqual(fromkindanddata(kind, b''), '')
            self.assertEqual(fromkindanddata(kind, b'\0'*kind), '\0')
            self.assertEqual(fromkindanddata(kind, NULL, 0), '')

        for kind in -1, 0, 3, 5, 8:
            self.assertRaises(SystemError, fromkindanddata, kind, b'')
        self.assertRaises(ValueError, fromkindanddata, 1, b'abc', -1)
        self.assertRaises(ValueError, fromkindanddata, 1, b'abc', PY_SSIZE_T_MIN)
        self.assertRaises(ValueError, fromkindanddata, 1, NULL, -1)
        self.assertRaises(ValueError, fromkindanddata, 1, NULL, PY_SSIZE_T_MIN)
        # CRASHES fromkindanddata(1, NULL, 1)

        # Reject invalid UCS-4 in every build, including after valid input.
        for invalid_char in (INVALID_CHAR, MAX_INVALID_CHAR):
            with self.subTest(invalid_char=invalid_char):
                ucs4_char = invalid_char.to_bytes(4, byteorder=sys.byteorder)
                self.assertRaises(SystemError, fromkindanddata, 4, ucs4_char)
                data = 'valid'.encode(enc4) + ucs4_char
                self.assertRaises(SystemError, fromkindanddata, 4, data)

    def test_substring(self):
        """Test PyUnicode_Substring()"""
        substring = _testlimitedcapi.unicode_substring

        strings = [
            'ab', 'ab\xa1\xa2',
            'ab\xa1\xa2\u4f60\u597d',
            'ab\xa1\xa2\u4f60\u597d\U0001f600\U0001f601'
        ]
        for s in strings:
            for start in [*range(0, len(s) + 2), PY_SSIZE_T_MAX]:
                for end in [*range(max(start-1, 0), len(s) + 2), PY_SSIZE_T_MAX]:
                    self.assertEqual(substring(s, start, end), s[start:end])

        self.assertRaises(IndexError, substring, 'abc', -1, 0)
        self.assertRaises(IndexError, substring, 'abc', PY_SSIZE_T_MIN, 0)
        self.assertRaises(IndexError, substring, 'abc', 0, -1)
        self.assertRaises(IndexError, substring, 'abc', 0, PY_SSIZE_T_MIN)
        # CRASHES substring(b'abc', 0, 0)
        # CRASHES substring([], 0, 0)
        # CRASHES substring(NULL, 0, 0)

    def _test_getlength(self, getlength, *, check):
        for s in ['', 'abc', '\xa1\xa2', '\u4f60\u597d', 'a\U0001f600',
                  'a\ud800b\udfffc', '\ud834\udd1e']:
            self.assertEqual(getlength(s), len(s))

        if check:
            self.assertRaises(TypeError, getlength, b'abc')
            self.assertRaises(TypeError, getlength, [])
        # CRASHES getlength(NULL)

    def test_getlength(self):
        """Test PyUnicode_GetLength()"""
        self._test_getlength(_testlimitedcapi.unicode_getlength, check=True)

    def test_getlength_macro(self):
        """Test PyUnicode_GET_LENGTH() macro"""
        self._test_getlength(_testcapi.unicode_getlength_macro, check=False)

    def _test_read_char(self, readchar, *, check, read_null_char):
        for s in ['abc', '\xa1\xa2', '\u4f60\u597d', 'a\U0001f600',
                  'a\ud800b\udfffc', '\ud834\udd1e']:
            for i, c in enumerate(s):
                self.assertEqual(readchar(s, i), ord(c))
            if read_null_char:
                self.assertEqual(readchar(s, len(s)), 0)
            elif check:
                self.assertRaises(IndexError, readchar, s, len(s))
            if check:
                self.assertRaises(IndexError, readchar, s, PY_SSIZE_T_MAX)
                self.assertRaises(IndexError, readchar, s, -1)
                self.assertRaises(IndexError, readchar, s, PY_SSIZE_T_MIN)
            else:
                # CRASHES on above test
                pass

        if check:
            # invalid type
            self.assertRaises(TypeError, readchar, b'abc', 0)
            self.assertRaises(TypeError, readchar, [], 0)
            # CRASHES readchar(NULL, 0)
        else:
            # CRASHES on above test
            pass

    def test_readchar(self):
        """Test PyUnicode_ReadChar()"""
        self._test_read_char(_testlimitedcapi.unicode_readchar,
                             check=True, read_null_char=False)

    def test_read_char_macro(self):
        """Test PyUnicode_READ_CHAR() macro"""
        self._test_read_char(_testcapi.unicode_read_char,
                             check=False, read_null_char=True)

    def test_read_macro(self):
        """Test PyUnicode_READ() macro"""
        self._test_read_char(_testcapi.unicode_read,
                             check=False, read_null_char=True)

    def test_fromobject(self):
        """Test PyUnicode_FromObject()"""
        fromobject = _testlimitedcapi.unicode_fromobject

        for s in ['abc', '\xa1\xa2', '\u4f60\u597d', 'a\U0001f600',
                  'a\ud800b\udfffc', '\ud834\udd1e']:
            self.assertEqual(fromobject(s), s)
            o = Str(s)
            s2 = fromobject(o)
            self.assertEqual(s2, s)
            self.assertIs(type(s2), str)
            self.assertIsNot(s2, s)

        self.assertRaises(TypeError, fromobject, b'abc')
        self.assertRaises(TypeError, fromobject, [])
        # CRASHES fromobject(NULL)

    @unittest.skipIf(ctypes is None, 'need ctypes')
    def test_from_format(self):
        """Test PyUnicode_FromFormat()"""
        # Length modifiers "j" and "t" are not tested here because ctypes does
        # not expose types for intmax_t and ptrdiff_t.
        # _testlimitedcapi.test_string_from_format() has a wider coverage of all
        # formats.
        from ctypes import (
            c_char_p,
            pythonapi, py_object, sizeof,
            c_int, c_long, c_longlong, c_ssize_t,
            c_uint, c_ulong, c_ulonglong, c_size_t, c_void_p,
            c_wchar, c_wchar_p)
        name = "PyUnicode_FromFormat"
        _PyUnicode_FromFormat = getattr(pythonapi, name)
        _PyUnicode_FromFormat.argtypes = (c_char_p,)
        _PyUnicode_FromFormat.restype = py_object

        def PyUnicode_FromFormat(format, *args):
            cargs = tuple(
                py_object(arg) if isinstance(arg, str) else arg
                for arg in args)
            return _PyUnicode_FromFormat(format, *cargs)

        def check_format(expected, format, *args):
            text = PyUnicode_FromFormat(format, *args)
            self.assertEqual(expected, text)

        # ascii format, non-ascii argument
        check_format('ascii\x7f=unicode\xe9',
                     b'ascii\x7f=%U', 'unicode\xe9')

        # non-ascii format, ascii argument: ensure that PyUnicode_FromFormatV()
        # raises an error
        self.assertRaisesRegex(ValueError,
            r'^PyUnicode_FromFormatV\(\) expects an ASCII-encoded format '
            'string, got a non-ASCII byte: 0xe9$',
            PyUnicode_FromFormat, b'unicode\xe9=%s', 'ascii')

        # test "%c"
        check_format('\uabcd',
                     b'%c', c_int(0xabcd))
        check_format('\U0010ffff',
                     b'%c', c_int(0x10ffff))
        with self.assertRaises(OverflowError):
            PyUnicode_FromFormat(b'%c', c_int(INVALID_CHAR))
        # Issue #18183
        check_format('\U00010000\U00100000',
                     b'%c%c', c_int(0x10000), c_int(0x100000))

        # test "%"
        check_format('%',
                     b'%%')
        check_format('%s',
                     b'%%s')
        check_format('[%]',
                     b'[%%]')
        check_format('%abc',
                     b'%%%s', b'abc')

        # test "%s" with empty string
        check_format('x=',
                     b'x=%s', b'')
        check_format('x=',
                     b'x=%0s', b'')
        check_format('x=',
                     b'x=%.3s', b'')

        # truncated string
        check_format('abc',
                     b'%.3s', b'abcdef')
        check_format('', b'%.0s', b'abcdef')
        check_format('abc[',
                     b'%.6s', 'abc[\u20ac]'.encode('utf8'))
        check_format('abc[\u20ac',
                     b'%.7s', 'abc[\u20ac]'.encode('utf8'))
        check_format('abc[\ufffd',
                     b'%.5s', b'abc[\xff]')
        check_format('abc[',
                     b'%.6s', b'abc[\xe2\x82]')
        check_format('abc[\ufffd]',
                     b'%.7s', b'abc[\xe2\x82]')
        check_format('abc[\ufffd',
                     b'%.7s', b'abc[\xe2\x82\0')
        check_format('      abc[',
                     b'%10.6s', 'abc[\u20ac]'.encode('utf8'))
        check_format('     abc[\u20ac',
                     b'%10.7s', 'abc[\u20ac]'.encode('utf8'))
        check_format('     abc[\ufffd',
                     b'%10.5s', b'abc[\xff]')
        check_format('      abc[',
                     b'%10.6s', b'abc[\xe2\x82]')
        check_format('    abc[\ufffd]',
                     b'%10.7s', b'abc[\xe2\x82]')

        check_format("'\\u20acABC'",
                     b'%A', '\u20acABC')
        check_format("'\\u20",
                     b'%.5A', '\u20acABCDEF')
        check_format("'\u20acABC'",
                     b'%R', '\u20acABC')
        check_format("'\u20acA",
                     b'%.3R', '\u20acABCDEF')
        check_format('\u20acAB',
                     b'%.3S', '\u20acABCDEF')
        check_format('\u20acAB',
                     b'%.3U', '\u20acABCDEF')
        check_format('', b'%.0A', 'abc')
        check_format('', b'%.0R', 'abc')
        check_format('', b'%.0S', 'abc')
        check_format('', b'%.0U', 'abc')
        check_format('', b'%.0T', py_object('abc'))
        check_format('', b'%.0N', py_object(str))

        check_format('\u20acAB',
                     b'%.3V', '\u20acABCDEF', None)
        check_format('', b'%.0V', 'abc', None)
        check_format('', b'%.0V', None, b'abc')
        check_format('abc[',
                     b'%.6V', None, 'abc[\u20ac]'.encode('utf8'))
        check_format('abc[\u20ac',
                     b'%.7V', None, 'abc[\u20ac]'.encode('utf8'))
        check_format('abc[\ufffd',
                     b'%.5V', None, b'abc[\xff]')
        check_format('abc[',
                     b'%.6V', None, b'abc[\xe2\x82]')
        check_format('abc[\ufffd]',
                     b'%.7V', None, b'abc[\xe2\x82]')
        check_format('      abc[',
                     b'%10.6V', None, 'abc[\u20ac]'.encode('utf8'))
        check_format('     abc[\u20ac',
                     b'%10.7V', None, 'abc[\u20ac]'.encode('utf8'))
        check_format('     abc[\ufffd',
                     b'%10.5V', None, b'abc[\xff]')
        check_format('      abc[',
                     b'%10.6V', None, b'abc[\xe2\x82]')
        check_format('    abc[\ufffd]',
                     b'%10.7V', None, b'abc[\xe2\x82]')
        check_format('     abc[\ufffd',
                     b'%10.7V', None, b'abc[\xe2\x82\0')

        # following tests comes from #7330
        # test width modifier and precision modifier with %S
        check_format("repr=  abc",
                     b'repr=%5S', 'abc')
        check_format("repr=ab",
                     b'repr=%.2S', 'abc')
        check_format("repr=   ab",
                     b'repr=%5.2S', 'abc')

        # test width modifier and precision modifier with %R
        check_format("repr=   'abc'",
                     b'repr=%8R', 'abc')
        check_format("repr='ab",
                     b'repr=%.3R', 'abc')
        check_format("repr=  'ab",
                     b'repr=%5.3R', 'abc')

        # test width modifier and precision modifier with %A
        check_format("repr=   'abc'",
                     b'repr=%8A', 'abc')
        check_format("repr='ab",
                     b'repr=%.3A', 'abc')
        check_format("repr=  'ab",
                     b'repr=%5.3A', 'abc')

        # test width modifier and precision modifier with %s
        check_format("repr=  abc",
                     b'repr=%5s', b'abc')
        check_format("repr=ab",
                     b'repr=%.2s', b'abc')
        check_format("repr=   ab",
                     b'repr=%5.2s', b'abc')

        # test width modifier and precision modifier with %U
        check_format("repr=  abc",
                     b'repr=%5U', 'abc')
        check_format("repr=ab",
                     b'repr=%.2U', 'abc')
        check_format("repr=   ab",
                     b'repr=%5.2U', 'abc')

        # test width modifier and precision modifier with %V
        check_format("repr=  abc",
                     b'repr=%5V', 'abc', b'123')
        check_format("repr=ab",
                     b'repr=%.2V', 'abc', b'123')
        check_format("repr=   ab",
                     b'repr=%5.2V', 'abc', b'123')
        check_format("repr=  123",
                     b'repr=%5V', None, b'123')
        check_format("repr=12",
                     b'repr=%.2V', None, b'123')
        check_format("repr=   12",
                     b'repr=%5.2V', None, b'123')

        # test integer formats (%i, %d, %u, %o, %x, %X)
        check_format('010',
                     b'%03i', c_int(10))
        check_format('0010',
                     b'%0.4i', c_int(10))
        for conv, signed, value, expected in [
            (b'i', True, -123, '-123'),
            (b'd', True, -123, '-123'),
            (b'u', False, 123, '123'),
            (b'o', False, 0o123, '123'),
            (b'x', False, 0xabc, 'abc'),
            (b'X', False, 0xabc, 'ABC'),
        ]:
            for mod, ctype in [
                (b'', c_int if signed else c_uint),
                (b'l', c_long if signed else c_ulong),
                (b'll', c_longlong if signed else c_ulonglong),
                (b'z', c_ssize_t if signed else c_size_t),
            ]:
                with self.subTest(format=b'%' + mod + conv):
                    check_format(expected,
                                 b'%' + mod + conv, ctype(value))

        # test long output
        min_longlong = -(2 ** (8 * sizeof(c_longlong) - 1))
        max_longlong = -min_longlong - 1
        check_format(str(min_longlong),
                     b'%lld', c_longlong(min_longlong))
        check_format(str(max_longlong),
                     b'%lld', c_longlong(max_longlong))
        max_ulonglong = 2 ** (8 * sizeof(c_ulonglong)) - 1
        check_format(str(max_ulonglong),
                     b'%llu', c_ulonglong(max_ulonglong))
        PyUnicode_FromFormat(b'%p', c_void_p(-1))

        # test padding (width and/or precision)
        check_format('123',        b'%2i', c_int(123))
        check_format('       123', b'%10i', c_int(123))
        check_format('0000000123', b'%010i', c_int(123))
        check_format('123       ', b'%-10i', c_int(123))
        check_format('123       ', b'%-010i', c_int(123))
        check_format('123',        b'%.2i', c_int(123))
        check_format('0000123',    b'%.7i', c_int(123))
        check_format('       123', b'%10.2i', c_int(123))
        check_format('   0000123', b'%10.7i', c_int(123))
        check_format('0000000123', b'%010.7i', c_int(123))
        check_format('0000123   ', b'%-10.7i', c_int(123))
        check_format('0000123   ', b'%-010.7i', c_int(123))

        check_format('-123',       b'%2i', c_int(-123))
        check_format('      -123', b'%10i', c_int(-123))
        check_format('-000000123', b'%010i', c_int(-123))
        check_format('-123      ', b'%-10i', c_int(-123))
        check_format('-123      ', b'%-010i', c_int(-123))
        check_format('-123',       b'%.2i', c_int(-123))
        check_format('-0000123',   b'%.7i', c_int(-123))
        check_format('      -123', b'%10.2i', c_int(-123))
        check_format('  -0000123', b'%10.7i', c_int(-123))
        check_format('-000000123', b'%010.7i', c_int(-123))
        check_format('-0000123  ', b'%-10.7i', c_int(-123))
        check_format('-0000123  ', b'%-010.7i', c_int(-123))

        check_format('123',        b'%2u', c_uint(123))
        check_format('       123', b'%10u', c_uint(123))
        check_format('0000000123', b'%010u', c_uint(123))
        check_format('123       ', b'%-10u', c_uint(123))
        check_format('123       ', b'%-010u', c_uint(123))
        check_format('123',        b'%.2u', c_uint(123))
        check_format('0000123',    b'%.7u', c_uint(123))
        check_format('       123', b'%10.2u', c_uint(123))
        check_format('   0000123', b'%10.7u', c_uint(123))
        check_format('0000000123', b'%010.7u', c_uint(123))
        check_format('0000123   ', b'%-10.7u', c_uint(123))
        check_format('0000123   ', b'%-010.7u', c_uint(123))

        check_format('123',        b'%2o', c_uint(0o123))
        check_format('       123', b'%10o', c_uint(0o123))
        check_format('0000000123', b'%010o', c_uint(0o123))
        check_format('123       ', b'%-10o', c_uint(0o123))
        check_format('123       ', b'%-010o', c_uint(0o123))
        check_format('123',        b'%.2o', c_uint(0o123))
        check_format('0000123',    b'%.7o', c_uint(0o123))
        check_format('       123', b'%10.2o', c_uint(0o123))
        check_format('   0000123', b'%10.7o', c_uint(0o123))
        check_format('0000000123', b'%010.7o', c_uint(0o123))
        check_format('0000123   ', b'%-10.7o', c_uint(0o123))
        check_format('0000123   ', b'%-010.7o', c_uint(0o123))

        check_format('abc',        b'%2x', c_uint(0xabc))
        check_format('       abc', b'%10x', c_uint(0xabc))
        check_format('0000000abc', b'%010x', c_uint(0xabc))
        check_format('abc       ', b'%-10x', c_uint(0xabc))
        check_format('abc       ', b'%-010x', c_uint(0xabc))
        check_format('abc',        b'%.2x', c_uint(0xabc))
        check_format('0000abc',    b'%.7x', c_uint(0xabc))
        check_format('       abc', b'%10.2x', c_uint(0xabc))
        check_format('   0000abc', b'%10.7x', c_uint(0xabc))
        check_format('0000000abc', b'%010.7x', c_uint(0xabc))
        check_format('0000abc   ', b'%-10.7x', c_uint(0xabc))
        check_format('0000abc   ', b'%-010.7x', c_uint(0xabc))

        check_format('ABC',        b'%2X', c_uint(0xabc))
        check_format('       ABC', b'%10X', c_uint(0xabc))
        check_format('0000000ABC', b'%010X', c_uint(0xabc))
        check_format('ABC       ', b'%-10X', c_uint(0xabc))
        check_format('ABC       ', b'%-010X', c_uint(0xabc))
        check_format('ABC',        b'%.2X', c_uint(0xabc))
        check_format('0000ABC',    b'%.7X', c_uint(0xabc))
        check_format('       ABC', b'%10.2X', c_uint(0xabc))
        check_format('   0000ABC', b'%10.7X', c_uint(0xabc))
        check_format('0000000ABC', b'%010.7X', c_uint(0xabc))
        check_format('0000ABC   ', b'%-10.7X', c_uint(0xabc))
        check_format('0000ABC   ', b'%-010.7X', c_uint(0xabc))

        # test %A
        check_format(r"%A:'abc\xe9\uabcd\U0010ffff'",
                     b'%%A:%A', 'abc\xe9\uabcd\U0010ffff')

        # test %V
        check_format('abc',
                     b'%V', 'abc', b'xyz')
        check_format('xyz',
                     b'%V', None, b'xyz')

        # test %ls
        check_format('abc', b'%ls', c_wchar_p('abc'))
        check_format('\u4eba\u6c11', b'%ls', c_wchar_p('\u4eba\u6c11'))
        check_format('\U0001f4bb+\U0001f40d',
                     b'%ls', c_wchar_p('\U0001f4bb+\U0001f40d'))
        check_format('   ab', b'%5.2ls', c_wchar_p('abc'))
        check_format('   \u4eba\u6c11', b'%5ls', c_wchar_p('\u4eba\u6c11'))
        check_format('  \U0001f4bb+\U0001f40d',
                     b'%5ls', c_wchar_p('\U0001f4bb+\U0001f40d'))
        check_format('\u4eba', b'%.1ls', c_wchar_p('\u4eba\u6c11'))
        check_format('\U0001f4bb' if sizeof(c_wchar) > 2 else '\ud83d',
                     b'%.1ls', c_wchar_p('\U0001f4bb+\U0001f40d'))
        check_format('\U0001f4bb+' if sizeof(c_wchar) > 2 else '\U0001f4bb',
                     b'%.2ls', c_wchar_p('\U0001f4bb+\U0001f40d'))
        check_format('', b'%.0ls', c_wchar_p('abc'))

        # test %lV
        check_format('abc',
                     b'%lV', 'abc', c_wchar_p('xyz'))
        check_format('xyz',
                     b'%lV', None, c_wchar_p('xyz'))
        check_format('\u4eba\u6c11',
                     b'%lV', None, c_wchar_p('\u4eba\u6c11'))
        check_format('\U0001f4bb+\U0001f40d',
                     b'%lV', None, c_wchar_p('\U0001f4bb+\U0001f40d'))
        check_format('   ab',
                     b'%5.2lV', None, c_wchar_p('abc'))
        check_format('   \u4eba\u6c11',
                     b'%5lV', None, c_wchar_p('\u4eba\u6c11'))
        check_format('  \U0001f4bb+\U0001f40d',
                     b'%5lV', None, c_wchar_p('\U0001f4bb+\U0001f40d'))
        check_format('\u4eba',
                     b'%.1lV', None, c_wchar_p('\u4eba\u6c11'))
        check_format('\U0001f4bb' if sizeof(c_wchar) > 2 else '\ud83d',
                     b'%.1lV', None, c_wchar_p('\U0001f4bb+\U0001f40d'))
        check_format('\U0001f4bb+' if sizeof(c_wchar) > 2 else '\U0001f4bb',
                     b'%.2lV', None, c_wchar_p('\U0001f4bb+\U0001f40d'))
        check_format('', b'%.0lV', None, c_wchar_p('abc'))

        # test %T
        check_format('type: str',
                     b'type: %T', py_object("abc"))
        check_format(f'type: st',
                     b'type: %.2T', py_object("abc"))
        check_format(f'type:        str',
                     b'type: %10T', py_object("abc"))

        class LocalType:
            pass
        obj = LocalType()
        fullname = f'{__name__}.{LocalType.__qualname__}'
        check_format(f'type: {fullname}',
                     b'type: %T', py_object(obj))
        fullname_alt = f'{__name__}:{LocalType.__qualname__}'
        check_format(f'type: {fullname_alt}',
                     b'type: %#T', py_object(obj))

        # test %N
        check_format('type: str',
                     b'type: %N', py_object(str))
        check_format(f'type: st',
                     b'type: %.2N', py_object(str))
        check_format(f'type:        str',
                     b'type: %10N', py_object(str))

        check_format(f'type: {fullname}',
                     b'type: %N', py_object(type(obj)))
        check_format(f'type: {fullname_alt}',
                     b'type: %#N', py_object(type(obj)))
        with self.assertRaisesRegex(TypeError, "%N argument must be a type"):
            check_format('type: str',
                         b'type: %N', py_object("abc"))

        # test variable width and precision
        check_format('  abc', b'%*s', c_int(5), b'abc')
        check_format('ab', b'%.*s', c_int(2), b'abc')
        check_format('   ab', b'%*.*s', c_int(5), c_int(2), b'abc')
        check_format('  abc', b'%*U', c_int(5), 'abc')
        check_format('ab', b'%.*U', c_int(2), 'abc')
        check_format('   ab', b'%*.*U', c_int(5), c_int(2), 'abc')
        check_format('   ab', b'%*.*V', c_int(5), c_int(2), None, b'abc')
        check_format('   ab', b'%*.*lV', c_int(5), c_int(2),
                     None, c_wchar_p('abc'))
        check_format('     123', b'%*i', c_int(8), c_int(123))
        check_format('00123', b'%.*i', c_int(5), c_int(123))
        check_format('   00123', b'%*.*i', c_int(8), c_int(5), c_int(123))

        # test %p
        # We cannot test the exact result,
        # because it returns a hex representation of a C pointer,
        # which is going to be different each time. But, we can test the format.
        p_format_regex = r'^0x[a-zA-Z0-9]{3,}$'
        p_format1 = PyUnicode_FromFormat(b'%p', 'abc')
        self.assertIsInstance(p_format1, str)
        self.assertRegex(p_format1, p_format_regex)

        p_format2 = PyUnicode_FromFormat(b'%p %p', '123456', b'xyz')
        self.assertIsInstance(p_format2, str)
        self.assertRegex(p_format2,
                         r'0x[a-zA-Z0-9]{3,} 0x[a-zA-Z0-9]{3,}')

        # Extra args are ignored:
        p_format3 = PyUnicode_FromFormat(b'%p', '123456', None, b'xyz')
        self.assertIsInstance(p_format3, str)
        self.assertRegex(p_format3, p_format_regex)

        # Test string decode from parameter of %s using utf-8.
        # b'\xe4\xba\xba\xe6\xb0\x91' is utf-8 encoded byte sequence of
        # '\u4eba\u6c11'
        check_format('repr=\u4eba\u6c11',
                     b'repr=%V', None, b'\xe4\xba\xba\xe6\xb0\x91')

        #Test replace error handler.
        check_format('repr=abc\ufffd',
                     b'repr=%V', None, b'abc\xff')

        # Issue #33817: empty strings
        check_format('',
                     b'')
        check_format('',
                     b'%s', b'')

        # test invalid format strings. these tests are just here
        # to check for crashes and should not be considered as specifications
        for fmt in (b'%', b'%0', b'%01', b'%.', b'%.1',
                    b'%0%s', b'%1%s', b'%.%s', b'%.1%s', b'%1abc',
                    b'%l', b'%ll', b'%z', b'%lls', b'%zs'):
            with self.subTest(fmt=fmt):
                self.assertRaisesRegex(SystemError, 'invalid format string',
                    PyUnicode_FromFormat, fmt, b'abc')
        self.assertRaisesRegex(SystemError, 'invalid format string',
            PyUnicode_FromFormat, b'%+i', c_int(10))

    def test_interninplace(self):
        """Test PyUnicode_InternInPlace()"""
        interninplace = _testlimitedcapi.unicode_interninplace

        s = b'abc'.decode()
        r = interninplace(s)
        self.assertEqual(r, 'abc')

        # CRASHES interninplace(b'abc')
        # CRASHES interninplace(NULL)

    def test_internfromstring(self):
        """Test PyUnicode_InternFromString()"""
        internfromstring = _testlimitedcapi.unicode_internfromstring

        self.assertEqual(internfromstring(b'abc'), 'abc')
        self.assertEqual(internfromstring(b'\xf0\x9f\x98\x80'), '\U0001f600')
        self.assertRaises(UnicodeDecodeError, internfromstring, b'\xc2')
        self.assertRaises(UnicodeDecodeError, internfromstring, b'\xa1')
        self.assertEqual(internfromstring(b''), '')

        # CRASHES internfromstring(NULL)

    def test_fromwidechar(self):
        """Test PyUnicode_FromWideChar()"""
        fromwidechar = _testlimitedcapi.unicode_fromwidechar

        if SIZEOF_WCHAR_T == 2:
            encoding = 'utf-16le' if sys.byteorder == 'little' else 'utf-16be'
        elif SIZEOF_WCHAR_T == 4:
            encoding = 'utf-32le' if sys.byteorder == 'little' else 'utf-32be'

        for s in '', 'abc', '\xa1\xa2', '\u4f60', '\U0001f600':
            b = s.encode(encoding)
            self.assertEqual(fromwidechar(b), s)
            self.assertEqual(fromwidechar(b + b'\0'*SIZEOF_WCHAR_T, -1), s)
        for s in '\ud83d', '\ude00':
            b = s.encode(encoding, 'surrogatepass')
            self.assertEqual(fromwidechar(b), s)
            self.assertEqual(fromwidechar(b + b'\0'*SIZEOF_WCHAR_T, -1), s)

        for s in ('a\0é日😀', '\ud800\udc00', '\ud800x\udcff'):
            data = s.encode(encoding, 'surrogatepass')
            self.assertEqual(fromwidechar(data),
                             data.decode(encoding, 'surrogatepass'))
        if SIZEOF_WCHAR_T == 4:
            for value in (0x110000, 0xffffffff):
                with self.assertRaises(ValueError):
                    fromwidechar(value.to_bytes(4, sys.byteorder))

        self.assertEqual(fromwidechar('abc'.encode(encoding), 2), 'ab')
        if SIZEOF_WCHAR_T == 2:
            self.assertEqual(fromwidechar('a\U0001f600'.encode(encoding), 2), 'a\ud83d')

        self.assertRaises(SystemError, fromwidechar, b'\0'*SIZEOF_WCHAR_T, -2)
        self.assertEqual(fromwidechar(NULL, 0), '')
        self.assertRaises(SystemError, fromwidechar, NULL, 1)
        self.assertRaises(SystemError, fromwidechar, NULL, PY_SSIZE_T_MAX)
        self.assertRaises(SystemError, fromwidechar, NULL, -1)
        self.assertRaises(SystemError, fromwidechar, NULL, -2)
        self.assertRaises(SystemError, fromwidechar, NULL, PY_SSIZE_T_MIN)

        # Reject overflowing byte sizes before examining the input buffer.
        for size in (PY_SSIZE_T_MAX // SIZEOF_WCHAR_T + 1,
                     PY_SSIZE_T_MAX - 1, PY_SSIZE_T_MAX):
            self.assertRaises(OverflowError, fromwidechar,
                              b'\0' * SIZEOF_WCHAR_T, size)

    def test_aswidechar(self):
        """Test PyUnicode_AsWideChar()"""
        unicode_aswidechar = _testlimitedcapi.unicode_aswidechar
        unicode_aswidechar_null = _testlimitedcapi.unicode_aswidechar_null

        wchar, size = unicode_aswidechar('abcdef', 2)
        self.assertEqual(size, 2)
        self.assertEqual(wchar, 'ab')

        wchar, size = unicode_aswidechar('abc', 3)
        self.assertEqual(size, 3)
        self.assertEqual(wchar, 'abc')
        self.assertEqual(unicode_aswidechar_null('abc', 10), 4)
        self.assertEqual(unicode_aswidechar_null('abc', 0), 4)

        wchar, size = unicode_aswidechar('abc', 4)
        self.assertEqual(size, 3)
        self.assertEqual(wchar, 'abc\0')

        wchar, size = unicode_aswidechar('abc', 10)
        self.assertEqual(size, 3)
        self.assertEqual(wchar, 'abc\0')

        wchar, size = unicode_aswidechar('abc\0def', 20)
        self.assertEqual(size, 7)
        self.assertEqual(wchar, 'abc\0def\0')
        self.assertEqual(unicode_aswidechar_null('abc\0def', 20), 8)

        nonbmp = chr(0x10ffff)
        if SIZEOF_WCHAR_T == 2:
            nchar = 2
        else: # SIZEOF_WCHAR_T == 4
            nchar = 1
        wchar, size = unicode_aswidechar(nonbmp, 10)
        self.assertEqual(size, nchar)
        self.assertEqual(wchar, nonbmp + '\0')
        self.assertEqual(unicode_aswidechar_null(nonbmp, 10), nchar + 1)

        self.assertRaises(TypeError, unicode_aswidechar, b'abc', 10)
        self.assertRaises(TypeError, unicode_aswidechar, [], 10)
        self.assertRaises(SystemError, unicode_aswidechar, NULL, 10)
        self.assertRaises(TypeError, unicode_aswidechar_null, b'abc', 10)
        self.assertRaises(TypeError, unicode_aswidechar_null, [], 10)
        self.assertRaises(SystemError, unicode_aswidechar_null, NULL, 10)

    def test_aswidecharstring(self):
        """Test PyUnicode_AsWideCharString()"""
        unicode_aswidecharstring = _testlimitedcapi.unicode_aswidecharstring
        unicode_aswidecharstring_null = _testlimitedcapi.unicode_aswidecharstring_null

        wchar, size = unicode_aswidecharstring('abc')
        self.assertEqual(size, 3)
        self.assertEqual(wchar, 'abc\0')
        self.assertEqual(unicode_aswidecharstring_null('abc'), 'abc')

        wchar, size = unicode_aswidecharstring('abc\0def')
        self.assertEqual(size, 7)
        self.assertEqual(wchar, 'abc\0def\0')
        self.assertRaises(ValueError, unicode_aswidecharstring_null, 'abc\0def')

        nonbmp = chr(0x10ffff)
        if SIZEOF_WCHAR_T == 2:
            nchar = 2
        else: # SIZEOF_WCHAR_T == 4
            nchar = 1
        wchar, size = unicode_aswidecharstring(nonbmp)
        self.assertEqual(size, nchar)
        self.assertEqual(wchar, nonbmp + '\0')
        self.assertEqual(unicode_aswidecharstring_null(nonbmp), nonbmp)

        self.assertRaises(TypeError, unicode_aswidecharstring, b'abc')
        self.assertRaises(TypeError, unicode_aswidecharstring, [])
        self.assertRaises(SystemError, unicode_aswidecharstring, NULL)
        self.assertRaises(TypeError, unicode_aswidecharstring_null, b'abc')
        self.assertRaises(TypeError, unicode_aswidecharstring_null, [])
        self.assertRaises(SystemError, unicode_aswidecharstring_null, NULL)

    def test_asucs4(self):
        """Test PyUnicode_AsUCS4()"""
        unicode_asucs4 = _testcapi.unicode_asucs4

        for s in ['abc', '\xa1\xa2', '\u4f60\u597d', 'a\U0001f600',
                  'a\ud800b\udfffc', '\ud834\udd1e']:
            l = len(s)
            self.assertEqual(unicode_asucs4(s, l, 1), s+'\0')
            self.assertEqual(unicode_asucs4(s, l, 0), s+'\uffff')
            self.assertEqual(unicode_asucs4(s, l+1, 1), s+'\0\uffff')
            self.assertEqual(unicode_asucs4(s, l+1, 0), s+'\0\uffff')
            self.assertRaises(SystemError, unicode_asucs4, s, l-1, 1)
            self.assertRaises(SystemError, unicode_asucs4, s, l-2, 0)
            s = '\0'.join([s, s])
            self.assertEqual(unicode_asucs4(s, len(s), 1), s+'\0')
            self.assertEqual(unicode_asucs4(s, len(s), 0), s+'\uffff')

        # CRASHES unicode_asucs4(b'abc', 1, 0)
        # CRASHES unicode_asucs4(b'abc', 1, 1)
        # CRASHES unicode_asucs4([], 1, 1)
        # CRASHES unicode_asucs4(NULL, 1, 0)
        # CRASHES unicode_asucs4(NULL, 1, 1)

    def test_asucs4copy(self):
        """Test PyUnicode_AsUCS4Copy()"""
        asucs4copy = _testcapi.unicode_asucs4copy

        for s in ['abc', '\xa1\xa2', '\u4f60\u597d', 'a\U0001f600',
                  'a\ud800b\udfffc', '\ud834\udd1e']:
            self.assertEqual(asucs4copy(s), s+'\0')
            s = '\0'.join([s, s])
            self.assertEqual(asucs4copy(s), s+'\0')

        # CRASHES asucs4copy(b'abc')
        # CRASHES asucs4copy([])
        # CRASHES asucs4copy(NULL)

    def test_fromordinal(self):
        """Test PyUnicode_FromOrdinal()"""
        fromordinal = _testlimitedcapi.unicode_fromordinal

        self.assertEqual(fromordinal(0), '\x00')
        self.assertEqual(fromordinal(0x61), 'a')
        self.assertEqual(fromordinal(0x20ac), '\u20ac')
        self.assertEqual(fromordinal(0x1f600), '\U0001f600')

        self.assertRaises(ValueError, fromordinal, INVALID_CHAR)
        self.assertRaises(ValueError, fromordinal, -1)

    def test_asutf8(self):
        """Test PyUnicode_AsUTF8()"""
        unicode_asutf8 = _testcapi.unicode_asutf8

        self.assertEqual(unicode_asutf8('abc', 4), b'abc\0')
        self.assertEqual(unicode_asutf8('абв', 7), b'\xd0\xb0\xd0\xb1\xd0\xb2\0')
        self.assertEqual(unicode_asutf8('\U0001f600', 5), b'\xf0\x9f\x98\x80\0')
        self.assertEqual(unicode_asutf8('abc\0def', 8), b'abc\0def\0')

        self.assertRaises(UnicodeEncodeError, unicode_asutf8, '\ud8ff', 0)
        self.assertRaises(TypeError, unicode_asutf8, b'abc', 0)
        self.assertRaises(TypeError, unicode_asutf8, [], 0)
        # CRASHES unicode_asutf8(NULL, 0)

    @threading_helper.requires_working_threading()
    def test_asutf8_race(self):
        """Test that there's no race condition in PyUnicode_AsUTF8()"""
        unicode_asutf8 = _testcapi.unicode_asutf8

        data = "😊"

        def worker():
            for _ in range(1000):
                self.assertEqual(unicode_asutf8(data, 5), b'\xf0\x9f\x98\x8a\0')

        threads = [Thread(target=worker) for _ in range(10)]
        with threading_helper.start_threads(threads):
            pass


    def test_asutf8andsize(self):
        """Test PyUnicode_AsUTF8AndSize()"""
        unicode_asutf8andsize = _testlimitedcapi.unicode_asutf8andsize
        unicode_asutf8andsize_null = _testlimitedcapi.unicode_asutf8andsize_null

        self.assertEqual(unicode_asutf8andsize('abc', 4), (b'abc\0', 3))
        self.assertEqual(unicode_asutf8andsize('абв', 7), (b'\xd0\xb0\xd0\xb1\xd0\xb2\0', 6))
        self.assertEqual(unicode_asutf8andsize('\U0001f600', 5), (b'\xf0\x9f\x98\x80\0', 4))
        self.assertEqual(unicode_asutf8andsize('abc\0def', 8), (b'abc\0def\0', 7))
        self.assertEqual(unicode_asutf8andsize_null('abc', 4), b'abc\0')
        self.assertEqual(unicode_asutf8andsize_null('abc\0def', 8), b'abc\0def\0')

        self.assertRaises(UnicodeEncodeError, unicode_asutf8andsize, '\ud8ff', 0)
        self.assertRaises(TypeError, unicode_asutf8andsize, b'abc', 0)
        self.assertRaises(TypeError, unicode_asutf8andsize, [], 0)
        self.assertRaises(UnicodeEncodeError, unicode_asutf8andsize_null, '\ud8ff', 0)
        self.assertRaises(TypeError, unicode_asutf8andsize_null, b'abc', 0)
        self.assertRaises(TypeError, unicode_asutf8andsize_null, [], 0)
        # CRASHES unicode_asutf8andsize(NULL, 0)
        # CRASHES unicode_asutf8andsize_null(NULL, 0)

    def test_getdefaultencoding(self):
        """Test PyUnicode_GetDefaultEncoding()"""
        getdefaultencoding = _testlimitedcapi.unicode_getdefaultencoding

        self.assertEqual(getdefaultencoding(), b'utf-8')

    def test_transform_decimal_and_space(self):
        """Test _PyUnicode_TransformDecimalAndSpaceToASCII()"""
        transform_decimal = _testinternalcapi._PyUnicode_TransformDecimalAndSpaceToASCII

        self.assertEqual(transform_decimal('123'),
                         '123')
        self.assertEqual(transform_decimal('\u0663.\u0661\u0664'),
                         '3.14')
        self.assertEqual(transform_decimal("\N{EM SPACE}3.14\N{EN SPACE}"),
                         " 3.14 ")
        self.assertEqual(transform_decimal('12\u20ac3'),
                         '12?')
        self.assertEqual(transform_decimal(''), '')

        self.assertRaises(SystemError, transform_decimal, b'123')
        self.assertRaises(SystemError, transform_decimal, [])
        # CRASHES transform_decimal(NULL)

    def test_concat(self):
        """Test PyUnicode_Concat()"""
        concat = _testlimitedcapi.unicode_concat

        self.assertEqual(concat('abc', 'def'), 'abcdef')
        self.assertEqual(concat('abc', 'где'), 'abcгде')
        self.assertEqual(concat('абв', 'def'), 'абвdef')
        self.assertEqual(concat('абв', 'где'), 'абвгде')
        self.assertEqual(concat('a\0b', 'c\0d'), 'a\0bc\0d')

        self.assertRaises(TypeError, concat, b'abc', 'def')
        self.assertRaises(TypeError, concat, 'abc', b'def')
        self.assertRaises(TypeError, concat, b'abc', b'def')
        self.assertRaises(TypeError, concat, [], 'def')
        self.assertRaises(TypeError, concat, 'abc', [])
        self.assertRaises(TypeError, concat, [], [])
        # CRASHES concat(NULL, 'def')
        # CRASHES concat('abc', NULL)

    def test_split(self):
        """Test PyUnicode_Split()"""
        split = _testlimitedcapi.unicode_split

        self.assertEqual(split('a|b|c|d', '|'), ['a', 'b', 'c', 'd'])
        self.assertEqual(split('a|b|c|d', '|', 2), ['a', 'b', 'c|d'])
        self.assertEqual(split('a|b|c|d', '|', PY_SSIZE_T_MAX),
                         ['a', 'b', 'c', 'd'])
        self.assertEqual(split('a|b|c|d', '|', -1), ['a', 'b', 'c', 'd'])
        self.assertEqual(split('a|b|c|d', '|', PY_SSIZE_T_MIN),
                         ['a', 'b', 'c', 'd'])
        self.assertEqual(split('a|b|c|d', '\u20ac'), ['a|b|c|d'])
        self.assertEqual(split('a||b|c||d', '||'), ['a', 'b|c', 'd'])
        self.assertEqual(split('а|б|в|г', '|'), ['а', 'б', 'в', 'г'])
        self.assertEqual(split('абабагаламага', 'а'),
                         ['', 'б', 'б', 'г', 'л', 'м', 'г', ''])
        self.assertEqual(split(' a\tb\nc\rd\ve\f', NULL),
                         ['a', 'b', 'c', 'd', 'e'])
        self.assertEqual(split('a\x85b\xa0c\u1680d\u2000e', NULL),
                         ['a', 'b', 'c', 'd', 'e'])

        self.assertRaises(ValueError, split, 'a|b|c|d', '')
        self.assertRaises(TypeError, split, 'a|b|c|d', ord('|'))
        self.assertRaises(TypeError, split, [], '|')
        # CRASHES split(NULL, '|')

    def test_rsplit(self):
        """Test PyUnicode_RSplit()"""
        rsplit = _testlimitedcapi.unicode_rsplit

        self.assertEqual(rsplit('a|b|c|d', '|'), ['a', 'b', 'c', 'd'])
        self.assertEqual(rsplit('a|b|c|d', '|', 2), ['a|b', 'c', 'd'])
        self.assertEqual(rsplit('a|b|c|d', '|', PY_SSIZE_T_MAX),
                         ['a', 'b', 'c', 'd'])
        self.assertEqual(rsplit('a|b|c|d', '|', -1), ['a', 'b', 'c', 'd'])
        self.assertEqual(rsplit('a|b|c|d', '|', PY_SSIZE_T_MIN),
                         ['a', 'b', 'c', 'd'])
        self.assertEqual(rsplit('a|b|c|d', '\u20ac'), ['a|b|c|d'])
        self.assertEqual(rsplit('a||b|c||d', '||'), ['a', 'b|c', 'd'])
        self.assertEqual(rsplit('а|б|в|г', '|'), ['а', 'б', 'в', 'г'])
        self.assertEqual(rsplit('абабагаламага', 'а'),
                         ['', 'б', 'б', 'г', 'л', 'м', 'г', ''])
        self.assertEqual(rsplit('aжbжcжd', 'ж'), ['a', 'b', 'c', 'd'])
        self.assertEqual(rsplit(' a\tb\nc\rd\ve\f', NULL),
                         ['a', 'b', 'c', 'd', 'e'])
        self.assertEqual(rsplit('a\x85b\xa0c\u1680d\u2000e', NULL),
                         ['a', 'b', 'c', 'd', 'e'])

        self.assertRaises(ValueError, rsplit, 'a|b|c|d', '')
        self.assertRaises(TypeError, rsplit, 'a|b|c|d', ord('|'))
        self.assertRaises(TypeError, rsplit, [], '|')
        # CRASHES rsplit(NULL, '|')

    def test_partition(self):
        """Test PyUnicode_Partition()"""
        partition = _testlimitedcapi.unicode_partition

        self.assertEqual(partition('a|b|c', '|'), ('a', '|', 'b|c'))
        self.assertEqual(partition('a||b||c', '||'), ('a', '||', 'b||c'))
        self.assertEqual(partition('а|б|в', '|'), ('а', '|', 'б|в'))
        self.assertEqual(partition('кабан', 'а'), ('к', 'а', 'бан'))
        self.assertEqual(partition('aжbжc', 'ж'), ('a', 'ж', 'bжc'))

        self.assertRaises(ValueError, partition, 'a|b|c', '')
        self.assertRaises(TypeError, partition, b'a|b|c', '|')
        self.assertRaises(TypeError, partition, 'a|b|c', b'|')
        self.assertRaises(TypeError, partition, 'a|b|c', ord('|'))
        self.assertRaises(TypeError, partition, [], '|')
        # CRASHES partition(NULL, '|')
        # CRASHES partition('a|b|c', NULL)

    def test_rpartition(self):
        """Test PyUnicode_RPartition()"""
        rpartition = _testlimitedcapi.unicode_rpartition

        self.assertEqual(rpartition('a|b|c', '|'), ('a|b', '|', 'c'))
        self.assertEqual(rpartition('a||b||c', '||'), ('a||b', '||', 'c'))
        self.assertEqual(rpartition('а|б|в', '|'), ('а|б', '|', 'в'))
        self.assertEqual(rpartition('кабан', 'а'), ('каб', 'а', 'н'))
        self.assertEqual(rpartition('aжbжc', 'ж'), ('aжb', 'ж', 'c'))

        self.assertRaises(ValueError, rpartition, 'a|b|c', '')
        self.assertRaises(TypeError, rpartition, b'a|b|c', '|')
        self.assertRaises(TypeError, rpartition, 'a|b|c', b'|')
        self.assertRaises(TypeError, rpartition, 'a|b|c', ord('|'))
        self.assertRaises(TypeError, rpartition, [], '|')
        # CRASHES rpartition(NULL, '|')
        # CRASHES rpartition('a|b|c', NULL)

    def test_splitlines(self):
        """Test PyUnicode_SplitLines()"""
        splitlines = _testlimitedcapi.unicode_splitlines

        self.assertEqual(splitlines('a\nb\rc\r\nd'), ['a', 'b', 'c', 'd'])
        self.assertEqual(splitlines('a\nb\rc\r\nd', True),
                         ['a\n', 'b\r', 'c\r\n', 'd'])
        self.assertEqual(splitlines('a\x85b\u2028c\u2029d'),
                         ['a', 'b', 'c', 'd'])
        self.assertEqual(splitlines('a\x85b\u2028c\u2029d', True),
                         ['a\x85', 'b\u2028', 'c\u2029', 'd'])
        self.assertEqual(splitlines('а\nб\rв\r\nг'), ['а', 'б', 'в', 'г'])

        self.assertRaises(TypeError, splitlines, b'a\nb\rc\r\nd')
        # CRASHES splitlines(NULL)

    def test_translate(self):
        """Test PyUnicode_Translate()"""
        translate = _testlimitedcapi.unicode_translate

        self.assertEqual(translate('abcd', {ord('a'): 'A', ord('b'): ord('B'), ord('c'): '<>'}), 'AB<>d')
        self.assertEqual(translate('абвг', {ord('а'): 'А', ord('б'): ord('Б'), ord('в'): '<>'}), 'АБ<>г')
        self.assertEqual(translate('abc', {}), 'abc')
        self.assertEqual(translate('abc', []), 'abc')
        self.assertRaises(UnicodeTranslateError, translate, 'abc', {ord('b'): None})
        self.assertRaises(UnicodeTranslateError, translate, 'abc', {ord('b'): None}, 'strict')
        self.assertRaises(LookupError, translate, 'abc', {ord('b'): None}, 'foo')
        self.assertEqual(translate('abc', {ord('b'): None}, 'ignore'), 'ac')
        self.assertEqual(translate('abc', {ord('b'): None}, 'replace'), 'a\ufffdc')
        self.assertEqual(translate('abc', {ord('b'): None}, 'backslashreplace'), r'a\x62c')
        # XXX Other error handlers do not support UnicodeTranslateError
        self.assertRaises(TypeError, translate, b'abc', [])
        self.assertRaises(TypeError, translate, 123, [])
        self.assertRaises(TypeError, translate, 'abc', {ord('a'): b'A'})
        self.assertRaises(TypeError, translate, 'abc', 123)
        self.assertRaises(TypeError, translate, 'abc', NULL)
        self.assertRaises(LookupError, translate, 'abc', {ord('b'): None}, 'foo')
        # CRASHES translate(NULL, [])

    def test_join(self):
        """Test PyUnicode_Join()"""
        join = _testlimitedcapi.unicode_join
        self.assertEqual(join('|', ['a', 'b', 'c']), 'a|b|c')
        self.assertEqual(join('|', ['a', '', 'c']), 'a||c')
        self.assertEqual(join('', ['a', 'b', 'c']), 'abc')
        self.assertEqual(join(NULL, ['a', 'b', 'c']), 'a b c')
        self.assertEqual(join('|', ['а', 'б', 'в']), 'а|б|в')
        self.assertEqual(join('ж', ['а', 'б', 'в']), 'ажбжв')
        self.assertRaises(TypeError, join, b'|', ['a', 'b', 'c'])
        self.assertRaises(TypeError, join, '|', [b'a', b'b', b'c'])
        self.assertRaises(TypeError, join, NULL, [b'a', b'b', b'c'])
        self.assertRaises(TypeError, join, '|', b'123')
        self.assertRaises(TypeError, join, '|', 123)
        self.assertRaises(SystemError, join, '|', NULL)

    def test_count(self):
        """Test PyUnicode_Count()"""
        unicode_count = _testlimitedcapi.unicode_count

        for str in "\xa1", "\u8000\u8080", "\ud800\udc02", "\U0001f100\U0001f1f1":
            for i, ch in enumerate(str):
                self.assertEqual(unicode_count(str, ch, 0, len(str)), 1)

        str = "!>_<!"
        self.assertEqual(unicode_count(str, 'z', 0, len(str)), 0)
        self.assertEqual(unicode_count(str, '', 0, len(str)), len(str)+1)
        # start < end
        self.assertEqual(unicode_count(str, '!', 1, len(str)+1), 1)
        self.assertEqual(unicode_count(str, '!', 1, PY_SSIZE_T_MAX), 1)
        # start >= end
        self.assertEqual(unicode_count(str, '!', 0, 0), 0)
        self.assertEqual(unicode_count(str, '!', len(str), 0), 0)
        # negative
        self.assertEqual(unicode_count(str, '!', -len(str), -1), 1)
        self.assertEqual(unicode_count(str, '!', -len(str)-1, -1), 1)
        self.assertEqual(unicode_count(str, '!', PY_SSIZE_T_MIN, -1), 1)
        # bad arguments
        self.assertRaises(TypeError, unicode_count, str, b'!', 0, len(str))
        self.assertRaises(TypeError, unicode_count, b"!>_<!", '!', 0, len(str))
        self.assertRaises(TypeError, unicode_count, str, ord('!'), 0, len(str))
        self.assertRaises(TypeError, unicode_count, [], '!', 0, len(str), 1)
        # CRASHES unicode_count(NULL, '!', 0, len(str))
        # CRASHES unicode_count(str, NULL, 0, len(str))

    def test_tailmatch(self):
        """Test PyUnicode_Tailmatch()"""
        tailmatch = _testlimitedcapi.unicode_tailmatch

        str = 'ababahalamaha'
        self.assertEqual(tailmatch(str, 'aba', 0, len(str), -1), 1)
        self.assertEqual(tailmatch(str, 'aha', 0, len(str), 1), 1)

        self.assertEqual(tailmatch(str, 'aba', 0, PY_SSIZE_T_MAX, -1), 1)
        self.assertEqual(tailmatch(str, 'aba', -len(str), PY_SSIZE_T_MAX, -1), 1)
        self.assertEqual(tailmatch(str, 'aba', PY_SSIZE_T_MIN, len(str), -1), 1)
        self.assertEqual(tailmatch(str, 'aha', 0, PY_SSIZE_T_MAX, 1), 1)
        self.assertEqual(tailmatch(str, 'aha', PY_SSIZE_T_MIN, len(str), 1), 1)

        self.assertEqual(tailmatch(str, 'z', 0, len(str), 1), 0)
        self.assertEqual(tailmatch(str, 'z', 0, len(str), -1), 0)
        self.assertEqual(tailmatch(str, '', 0, len(str), 1), 1)
        self.assertEqual(tailmatch(str, '', 0, len(str), -1), 1)

        self.assertEqual(tailmatch(str, 'ba', 0, len(str)-1, -1), 0)
        self.assertEqual(tailmatch(str, 'ba', 1, len(str)-1, -1), 1)
        self.assertEqual(tailmatch(str, 'aba', 1, len(str)-1, -1), 0)
        self.assertEqual(tailmatch(str, 'ba', -len(str)+1, -1, -1), 1)
        self.assertEqual(tailmatch(str, 'ah', 0, len(str), 1), 0)
        self.assertEqual(tailmatch(str, 'ah', 0, len(str)-1, 1), 1)
        self.assertEqual(tailmatch(str, 'ah', -len(str), -1, 1), 1)

        # bad arguments
        self.assertRaises(TypeError, tailmatch, str, ('aba', 'aha'), 0, len(str), -1)
        self.assertRaises(TypeError, tailmatch, str, ('aba', 'aha'), 0, len(str), 1)
        # CRASHES tailmatch(NULL, 'aba', 0, len(str), -1)
        # CRASHES tailmatch(str, NULL, 0, len(str), -1)

    def test_find(self):
        """Test PyUnicode_Find()"""
        find = _testlimitedcapi.unicode_find

        for str in "\xa1", "\u8000\u8080", "\ud800\udc02", "\U0001f100\U0001f1f1":
            for i, ch in enumerate(str):
                self.assertEqual(find(str, ch, 0, len(str), 1), i)
                self.assertEqual(find(str, ch, 0, len(str), -1), i)

        str = "!>_<!"
        self.assertEqual(find(str, 'z', 0, len(str), 1), -1)
        self.assertEqual(find(str, 'z', 0, len(str), -1), -1)
        self.assertEqual(find(str, '', 0, len(str), 1), 0)
        self.assertEqual(find(str, '', 0, len(str), -1), len(str))
        # start < end
        self.assertEqual(find(str, '!', 1, len(str)+1, 1), 4)
        self.assertEqual(find(str, '!', 1, PY_SSIZE_T_MAX, 1), 4)
        self.assertEqual(find(str, '!', 0, len(str)+1, -1), 4)
        self.assertEqual(find(str, '!', 0, PY_SSIZE_T_MAX, -1), 4)
        # start >= end
        self.assertEqual(find(str, '!', 0, 0, 1), -1)
        self.assertEqual(find(str, '!', 0, 0, -1), -1)
        self.assertEqual(find(str, '!', len(str), 0, 1), -1)
        self.assertEqual(find(str, '!', len(str), 0, -1), -1)
        # negative
        self.assertEqual(find(str, '!', -len(str), -1, 1), 0)
        self.assertEqual(find(str, '!', -len(str), -1, -1), 0)
        self.assertEqual(find(str, '!', PY_SSIZE_T_MIN, -1, 1), 0)
        self.assertEqual(find(str, '!', PY_SSIZE_T_MIN, -1, -1), 0)
        self.assertEqual(find(str, '!', PY_SSIZE_T_MIN, PY_SSIZE_T_MAX, 1), 0)
        self.assertEqual(find(str, '!', PY_SSIZE_T_MIN, PY_SSIZE_T_MAX, -1), 4)
        # bad arguments
        self.assertRaises(TypeError, find, str, b'!', 0, len(str), 1)
        self.assertRaises(TypeError, find, b"!>_<!", '!', 0, len(str), 1)
        self.assertRaises(TypeError, find, str, ord('!'), 0, len(str), 1)
        self.assertRaises(TypeError, find, [], '!', 0, len(str), 1)
        # CRASHES find(NULL, '!', 0, len(str), 1)
        # CRASHES find(str, NULL, 0, len(str), 1)

    def test_findchar(self):
        """Test PyUnicode_FindChar()"""
        unicode_findchar = _testlimitedcapi.unicode_findchar

        for str in "\xa1", "\u8000\u8080", "\ud800\udc02", "\U0001f100\U0001f1f1":
            for i, ch in enumerate(str):
                self.assertEqual(unicode_findchar(str, ord(ch), 0, len(str), 1), i)
                self.assertEqual(unicode_findchar(str, ord(ch), 0, len(str), -1), i)

        str = "!>_<!"
        self.assertEqual(unicode_findchar(str, INVALID_CHAR, 0, len(str), 1), -1)
        self.assertEqual(unicode_findchar(str, INVALID_CHAR, 0, len(str), -1), -1)
        # start < end
        self.assertEqual(unicode_findchar(str, ord('!'), 1, len(str)+1, 1), 4)
        self.assertEqual(unicode_findchar(str, ord('!'), 1, PY_SSIZE_T_MAX, 1), 4)
        self.assertEqual(unicode_findchar(str, ord('!'), 0, len(str)+1, -1), 4)
        self.assertEqual(unicode_findchar(str, ord('!'), 0, PY_SSIZE_T_MAX, -1), 4)
        # start >= end
        self.assertEqual(unicode_findchar(str, ord('!'), 0, 0, 1), -1)
        self.assertEqual(unicode_findchar(str, ord('!'), 0, 0, -1), -1)
        self.assertEqual(unicode_findchar(str, ord('!'), len(str), 0, 1), -1)
        self.assertEqual(unicode_findchar(str, ord('!'), len(str), 0, -1), -1)
        # negative
        self.assertEqual(unicode_findchar(str, ord('!'), -len(str), -1, 1), 0)
        self.assertEqual(unicode_findchar(str, ord('!'), -len(str), -1, -1), 0)
        self.assertEqual(unicode_findchar(str, ord('!'), PY_SSIZE_T_MIN, -1, 1), 0)
        self.assertEqual(unicode_findchar(str, ord('!'), PY_SSIZE_T_MIN, -1, -1), 0)
        self.assertEqual(unicode_findchar(str, ord('!'), PY_SSIZE_T_MIN, PY_SSIZE_T_MAX, 1), 0)
        self.assertEqual(unicode_findchar(str, ord('!'), PY_SSIZE_T_MIN, PY_SSIZE_T_MAX, -1), 4)
        # bad arguments
        # CRASHES unicode_findchar(b"!>_<!", ord('!'), 0, len(str), 1)
        # CRASHES unicode_findchar([], ord('!'), 0, len(str), 1)
        # CRASHES unicode_findchar(NULL, ord('!'), 0, len(str), 1), 1)

    def test_replace(self):
        """Test PyUnicode_Replace()"""
        replace = _testlimitedcapi.unicode_replace

        str = 'abracadabra'
        self.assertEqual(replace(str, 'a', '='), '=br=c=d=br=')
        self.assertEqual(replace(str, 'a', '<>'), '<>br<>c<>d<>br<>')
        self.assertEqual(replace(str, 'abra', '='), '=cad=')
        self.assertEqual(replace(str, 'a', '=', 2), '=br=cadabra')
        self.assertEqual(replace(str, 'a', '=', 0), str)
        self.assertEqual(replace(str, 'a', '=', PY_SSIZE_T_MAX), '=br=c=d=br=')
        self.assertEqual(replace(str, 'a', '=', -1), '=br=c=d=br=')
        self.assertEqual(replace(str, 'a', '=', PY_SSIZE_T_MIN), '=br=c=d=br=')
        self.assertEqual(replace(str, 'z', '='), str)
        self.assertEqual(replace(str, '', '='), '=a=b=r=a=c=a=d=a=b=r=a=')
        self.assertEqual(replace(str, 'a', 'ж'), 'жbrжcжdжbrж')
        self.assertEqual(replace('абабагаламага', 'а', '='), '=б=б=г=л=м=г=')
        self.assertEqual(replace('Баден-Баден', 'Баден', 'Baden'), 'Baden-Baden')
        # bad arguments
        self.assertRaises(TypeError, replace, 'a', 'a', b'=')
        self.assertRaises(TypeError, replace, 'a', b'a', '=')
        self.assertRaises(TypeError, replace, b'a', 'a', '=')
        self.assertRaises(TypeError, replace, 'a', 'a', ord('='))
        self.assertRaises(TypeError, replace, 'a', ord('a'), '=')
        self.assertRaises(TypeError, replace, [], 'a', '=')
        # CRASHES replace('a', 'a', NULL)
        # CRASHES replace('a', NULL, '=')
        # CRASHES replace(NULL, 'a', '=')

    def test_compare(self):
        """Test PyUnicode_Compare()"""
        compare = _testlimitedcapi.unicode_compare

        self.assertEqual(compare('abc', 'abc'), 0)
        self.assertEqual(compare('abc', 'def'), -1)
        self.assertEqual(compare('def', 'abc'), 1)
        self.assertEqual(compare('abc', 'abc\0def'), -1)
        self.assertEqual(compare('abc\0def', 'abc\0def'), 0)
        self.assertEqual(compare('абв', 'abc'), 1)

        self.assertRaises(TypeError, compare, b'abc', 'abc')
        self.assertRaises(TypeError, compare, 'abc', b'abc')
        self.assertRaises(TypeError, compare, b'abc', b'abc')
        self.assertRaises(TypeError, compare, [], 'abc')
        self.assertRaises(TypeError, compare, 'abc', [])
        self.assertRaises(TypeError, compare, [], [])
        # CRASHES compare(NULL, 'abc')
        # CRASHES compare('abc', NULL)

    def test_comparewithasciistring(self):
        """Test PyUnicode_CompareWithASCIIString()"""
        comparewithasciistring = _testlimitedcapi.unicode_comparewithasciistring

        self.assertEqual(comparewithasciistring('abc', b'abc'), 0)
        self.assertEqual(comparewithasciistring('abc', b'def'), -1)
        self.assertEqual(comparewithasciistring('def', b'abc'), 1)
        self.assertEqual(comparewithasciistring('abc', b'abc\0def'), 0)
        self.assertEqual(comparewithasciistring('abc\0def', b'abc\0def'), 1)
        self.assertEqual(comparewithasciistring('абв', b'abc'), 1)

        # CRASHES comparewithasciistring(b'abc', b'abc')
        # CRASHES comparewithasciistring([], b'abc')
        # CRASHES comparewithasciistring(NULL, b'abc')

    def test_equaltoutf8(self):
        # Test PyUnicode_EqualToUTF8()
        equaltoutf8 = _testlimitedcapi.unicode_equaltoutf8
        asutf8andsize = _testlimitedcapi.unicode_asutf8andsize

        strings = [
            'abc', '\xa1\xa2\xa3', '\u4f60\u597d\u4e16',
            '\U0001f600\U0001f601\U0001f602',
            '\U0010ffff',
        ]
        for s in strings:
            # Call PyUnicode_AsUTF8AndSize() which creates the UTF-8
            # encoded string cached in the Unicode object.
            asutf8andsize(s, 0)
            b = s.encode()
            self.assertEqual(equaltoutf8(s, b), 1)  # Use the UTF-8 cache.
            s2 = b.decode()  # New Unicode object without the UTF-8 cache.
            self.assertEqual(equaltoutf8(s2, b), 1)
            self.assertEqual(equaltoutf8(s + 'x', b + b'x'), 1)
            self.assertEqual(equaltoutf8(s + 'x', b + b'y'), 0)
            self.assertEqual(equaltoutf8(s, b + b'\0'), 1)
            self.assertEqual(equaltoutf8(s2, b + b'\0'), 1)
            self.assertEqual(equaltoutf8(s + '\0', b + b'\0'), 0)
            self.assertEqual(equaltoutf8(s + '\0', b), 0)
            self.assertEqual(equaltoutf8(s2, b + b'x'), 0)
            self.assertEqual(equaltoutf8(s2, b[:-1]), 0)
            self.assertEqual(equaltoutf8(s2, b[:-1] + b'x'), 0)

        self.assertEqual(equaltoutf8('', b''), 1)
        self.assertEqual(equaltoutf8('', b'\0'), 1)

        # embedded null chars/bytes
        self.assertEqual(equaltoutf8('abc', b'abc\0def\0'), 1)
        self.assertEqual(equaltoutf8('a\0bc', b'abc'), 0)
        self.assertEqual(equaltoutf8('abc', b'a\0bc'), 0)

        # Surrogate characters are always treated as not equal
        self.assertEqual(equaltoutf8('\udcfe',
                            '\udcfe'.encode("utf8", "surrogateescape")), 0)
        self.assertEqual(equaltoutf8('\udcfe',
                            '\udcfe'.encode("utf8", "surrogatepass")), 0)
        self.assertEqual(equaltoutf8('\ud801',
                            '\ud801'.encode("utf8", "surrogatepass")), 0)

    def test_equaltoutf8andsize(self):
        # Test PyUnicode_EqualToUTF8AndSize()
        equaltoutf8andsize = _testlimitedcapi.unicode_equaltoutf8andsize
        asutf8andsize = _testlimitedcapi.unicode_asutf8andsize

        strings = [
            'abc', '\xa1\xa2\xa3', '\u4f60\u597d\u4e16',
            '\U0001f600\U0001f601\U0001f602',
            '\U0010ffff',
        ]
        for s in strings:
            # Call PyUnicode_AsUTF8AndSize() which creates the UTF-8
            # encoded string cached in the Unicode object.
            asutf8andsize(s, 0)
            b = s.encode()
            self.assertEqual(equaltoutf8andsize(s, b), 1)  # Use the UTF-8 cache.
            s2 = b.decode()  # New Unicode object without the UTF-8 cache.
            self.assertEqual(equaltoutf8andsize(s2, b), 1)
            self.assertEqual(equaltoutf8andsize(s + 'x', b + b'x'), 1)
            self.assertEqual(equaltoutf8andsize(s + 'x', b + b'y'), 0)
            self.assertEqual(equaltoutf8andsize(s, b + b'\0'), 0)
            self.assertEqual(equaltoutf8andsize(s2, b + b'\0'), 0)
            self.assertEqual(equaltoutf8andsize(s + '\0', b + b'\0'), 1)
            self.assertEqual(equaltoutf8andsize(s + '\0', b), 0)
            self.assertEqual(equaltoutf8andsize(s2, b + b'x'), 0)
            self.assertEqual(equaltoutf8andsize(s2, b[:-1]), 0)
            self.assertEqual(equaltoutf8andsize(s2, b[:-1] + b'x'), 0)
            # Not null-terminated,
            self.assertEqual(equaltoutf8andsize(s, b + b'x', len(b)), 1)
            self.assertEqual(equaltoutf8andsize(s2, b + b'x', len(b)), 1)
            self.assertEqual(equaltoutf8andsize(s + '\0', b + b'\0x', len(b) + 1), 1)
            self.assertEqual(equaltoutf8andsize(s2, b, len(b) - 1), 0)
            self.assertEqual(equaltoutf8andsize(s, b, -1), 0)
            self.assertEqual(equaltoutf8andsize(s, b, PY_SSIZE_T_MAX), 0)
            self.assertEqual(equaltoutf8andsize(s, b, PY_SSIZE_T_MIN), 0)

        self.assertEqual(equaltoutf8andsize('', b''), 1)
        self.assertEqual(equaltoutf8andsize('', b'\0'), 0)
        self.assertEqual(equaltoutf8andsize('', b'x', 0), 1)

        # embedded null chars/bytes
        self.assertEqual(equaltoutf8andsize('abc\0def', b'abc\0def'), 1)
        self.assertEqual(equaltoutf8andsize('abc\0def\0', b'abc\0def\0'), 1)

        # Surrogate characters are always treated as not equal
        self.assertEqual(equaltoutf8andsize('\udcfe',
                            '\udcfe'.encode("utf8", "surrogateescape")), 0)
        self.assertEqual(equaltoutf8andsize('\udcfe',
                            '\udcfe'.encode("utf8", "surrogatepass")), 0)
        self.assertEqual(equaltoutf8andsize('\ud801',
                            '\ud801'.encode("utf8", "surrogatepass")), 0)

        def check_not_equal_encoding(text, encoding):
            self.assertEqual(equaltoutf8andsize(text, text.encode(encoding)), 0)
            self.assertNotEqual(text.encode(encoding), text.encode("utf8"))

        # Strings encoded to other encodings are not equal to expected UTF8-encoding string
        check_not_equal_encoding('Stéphane', 'latin1')
        check_not_equal_encoding('Stéphane', 'utf-16-le')  # embedded null characters
        check_not_equal_encoding('北京市', 'gbk')

        # CRASHES equaltoutf8andsize('abc', b'abc', -1)
        # CRASHES equaltoutf8andsize(b'abc', b'abc')
        # CRASHES equaltoutf8andsize([], b'abc')
        # CRASHES equaltoutf8andsize(NULL, b'abc')
        # CRASHES equaltoutf8andsize('abc', NULL)

    def test_richcompare(self):
        """Test PyUnicode_RichCompare()"""
        richcompare = _testlimitedcapi.unicode_richcompare

        LT, LE, EQ, NE, GT, GE = range(6)
        strings = ('abc', 'абв', '\U0001f600', 'abc\0')
        for s1 in strings:
            for s2 in strings:
                self.assertIs(richcompare(s1, s2, LT), s1 < s2)
                self.assertIs(richcompare(s1, s2, LE), s1 <= s2)
                self.assertIs(richcompare(s1, s2, EQ), s1 == s2)
                self.assertIs(richcompare(s1, s2, NE), s1 != s2)
                self.assertIs(richcompare(s1, s2, GT), s1 > s2)
                self.assertIs(richcompare(s1, s2, GE), s1 >= s2)

        for op in LT, LE, EQ, NE, GT, GE:
            self.assertIs(richcompare(b'abc', 'abc', op), NotImplemented)
            self.assertIs(richcompare('abc', b'abc', op), NotImplemented)
            self.assertIs(richcompare(b'abc', b'abc', op), NotImplemented)
            self.assertIs(richcompare([], 'abc', op), NotImplemented)
            self.assertIs(richcompare('abc', [], op), NotImplemented)
            self.assertIs(richcompare([], [], op), NotImplemented)

            # CRASHES richcompare(NULL, 'abc', op)
            # CRASHES richcompare('abc', NULL, op)

    def test_equal(self):
        """Test PyUnicode_Equal()"""
        equal = _testlimitedcapi.unicode_equal

        strings = ('abc', 'абв', '\U0001f600', 'abc\0')
        for s1 in strings:
            for s2 in strings:
                self.assertEqual(equal(s1, s2), int(s1 == s2))

        self.assertRaises(TypeError, equal, 'str', b'bytes')
        self.assertRaises(TypeError, equal, b'bytes', 'str')
        self.assertRaises(TypeError, equal, 12, 34)

        # CRASHES equal(NULL, 'abc')
        # CRASHES equal('abc', NULL)

    def test_format(self):
        """Test PyUnicode_Format()"""
        format = _testlimitedcapi.unicode_format

        self.assertEqual(format('x=%d!', 42), 'x=42!')
        self.assertEqual(format('x=%d!', (42,)), 'x=42!')
        self.assertEqual(format('x=%d y=%s!', (42, [])), 'x=42 y=[]!')

        self.assertRaises(SystemError, format, 'x=%d!', NULL)
        self.assertRaises(SystemError, format, NULL, 42)

    def test_contains(self):
        """Test PyUnicode_Contains()"""
        contains = _testlimitedcapi.unicode_contains

        self.assertEqual(contains('abcd', ''), 1)
        self.assertEqual(contains('abcd', 'b'), 1)
        self.assertEqual(contains('abcd', 'x'), 0)
        self.assertEqual(contains('abcd', 'ж'), 0)
        self.assertEqual(contains('abcd', '\0'), 0)
        self.assertEqual(contains('abc\0def', '\0'), 1)
        self.assertEqual(contains('abcd', 'bc'), 1)

        self.assertRaises(TypeError, contains, b'abcd', 'b')
        self.assertRaises(TypeError, contains, 'abcd', b'b')
        self.assertRaises(TypeError, contains, b'abcd', b'b')
        self.assertRaises(TypeError, contains, [], 'b')
        self.assertRaises(TypeError, contains, 'abcd', ord('b'))
        # CRASHES contains(NULL, 'b')
        # CRASHES contains('abcd', NULL)

    def test_isidentifier(self):
        """Test PyUnicode_IsIdentifier()"""
        isidentifier = _testlimitedcapi.unicode_isidentifier

        self.assertEqual(isidentifier("a"), 1)
        self.assertEqual(isidentifier("b0"), 1)
        self.assertEqual(isidentifier("µ"), 1)
        self.assertEqual(isidentifier("𝔘𝔫𝔦𝔠𝔬𝔡𝔢"), 1)

        self.assertEqual(isidentifier(""), 0)
        self.assertEqual(isidentifier(" "), 0)
        self.assertEqual(isidentifier("["), 0)
        self.assertEqual(isidentifier("©"), 0)
        self.assertEqual(isidentifier("0"), 0)
        self.assertEqual(isidentifier("32M"), 0)

        # CRASHES isidentifier(b"a")
        # CRASHES isidentifier([])
        # CRASHES isidentifier(NULL)

    def test_copycharacters(self):
        """Test PyUnicode_CopyCharacters()"""
        unicode_copycharacters = _testcapi.unicode_copycharacters

        strings = [
            # all strings have exactly 5 characters
            'abcde', '\xa1\xa2\xa3\xa4\xa5',
            '\u4f60\u597d\u4e16\u754c\uff01',
            '\U0001f600\U0001f601\U0001f602\U0001f603\U0001f604'
        ]

        for idx, from_ in enumerate(strings):
            # wide -> narrow: exceed maxchar limitation
            for to in strings[:idx]:
                self.assertRaises(
                    SystemError,
                    unicode_copycharacters, to, 0, from_, 0, 5
                )
            # same kind
            for from_start in range(5):
                self.assertEqual(
                    unicode_copycharacters(from_, 0, from_, from_start, 5),
                    (from_[from_start:from_start+5].ljust(5, '\0'),
                     5-from_start)
                )
            for to_start in range(5):
                self.assertEqual(
                    unicode_copycharacters(from_, to_start, from_, to_start, 5),
                    (from_[to_start:to_start+5].rjust(5, '\0'),
                     5-to_start)
                )
            # narrow -> wide
            # Tests omitted since this creates invalid strings.

        s = strings[0]
        self.assertRaises(IndexError, unicode_copycharacters, s, 6, s, 0, 5)
        self.assertRaises(IndexError, unicode_copycharacters, s, PY_SSIZE_T_MAX, s, 0, 5)
        self.assertRaises(IndexError, unicode_copycharacters, s, -1, s, 0, 5)
        self.assertRaises(IndexError, unicode_copycharacters, s, PY_SSIZE_T_MIN, s, 0, 5)
        self.assertRaises(IndexError, unicode_copycharacters, s, 0, s, 6, 5)
        self.assertRaises(IndexError, unicode_copycharacters, s, 0, s, PY_SSIZE_T_MAX, 5)
        self.assertRaises(IndexError, unicode_copycharacters, s, 0, s, -1, 5)
        self.assertRaises(IndexError, unicode_copycharacters, s, 0, s, PY_SSIZE_T_MIN, 5)
        self.assertRaises(SystemError, unicode_copycharacters, s, 1, s, 0, 5)
        self.assertRaises(SystemError, unicode_copycharacters, s, 1, s, 0, PY_SSIZE_T_MAX)
        self.assertRaises(SystemError, unicode_copycharacters, s, 0, s, 0, -1)
        self.assertRaises(SystemError, unicode_copycharacters, s, 0, s, 0, PY_SSIZE_T_MIN)
        self.assertRaises(SystemError, unicode_copycharacters, s, 0, b'', 0, 0)
        self.assertRaises(SystemError, unicode_copycharacters, s, 0, [], 0, 0)

        # A string with 2 references cannot be modified
        with self.assertRaisesRegex(SystemError, USED_STR_ERROR):
            unicode_copycharacters('abc', 0, 'abc', 0, 1, incref=True)

        # CRASHES unicode_copycharacters(s, 0, NULL, 0, 0)
        # TODO: Test PyUnicode_CopyCharacters() with non-unicode and
        # non-modifiable unicode as "to".

    def test_pep393_utf8_caching_bug(self):
        # Issue #25709: Problem with string concatenation and utf-8 cache
        getargs_s_hash = _testcapi.getargs_s_hash
        for k in 0x24, 0xa4, 0x20ac, 0x1f40d:
            s = ''
            for i in range(5):
                # Due to CPython specific optimization the 's' string can be
                # resized in-place.
                s += chr(k)
                # Parsing with the "s#" format code calls indirectly
                # PyUnicode_AsUTF8AndSize() which creates the UTF-8
                # encoded string cached in the Unicode object.
                self.assertEqual(getargs_s_hash(s), chr(k).encode() * (i + 1))
                # Check that the second call returns the same result
                self.assertEqual(getargs_s_hash(s), chr(k).encode() * (i + 1))

    def test_GET_CACHED_HASH(self):
        """Test PyUnstable_Unicode_GET_CACHED_HASH()"""
        unicode_GET_CACHED_HASH = _testcapi.unicode_GET_CACHED_HASH
        content_bytes = b'some new string'
        # avoid parser interning & constant folding
        obj = str(content_bytes, 'ascii')
        # impl detail: fresh strings do not have cached hash
        self.assertEqual(unicode_GET_CACHED_HASH(obj), -1)
        # impl detail: adding string to a dict caches its hash
        {obj: obj}
        # impl detail: ASCII string hashes are equal to bytes ones
        self.assertEqual(unicode_GET_CACHED_HASH(obj), hash(content_bytes))

    def test_kind(self):
        """Test PyUnicode_KIND()"""
        unicode_kind = _testcapi.unicode_kind
        self.assertEqual(unicode_kind('ascii'), PyUnicode_1BYTE_KIND)
        self.assertEqual(unicode_kind('latin1:\xe9'), PyUnicode_1BYTE_KIND)
        self.assertEqual(unicode_kind('bmp:\u20ac'), PyUnicode_2BYTE_KIND)
        self.assertEqual(unicode_kind('\U0010ffff'), PyUnicode_4BYTE_KIND)

        # CRASHES unicode_kind(NULL)

    def test_max_char_value(self):
        """Test PyUnicode_MAX_CHAR_VALUE()"""
        max_char_value = _testcapi.unicode_max_char_value
        self.assertEqual(max_char_value('ascii'), 0x7f)
        self.assertEqual(max_char_value('latin1:\xe9'), 0xff)
        self.assertEqual(max_char_value('bmp:\u20ac'), 0xffff)
        self.assertEqual(max_char_value(chr(0x10_0000)), 0x10_ffff)

        # CRASHES max_char_value(NULL)

    def test_check_interned(self):
        """Test PyUnicode_CHECK_INTERNED() macro"""
        check_interned = _testcapi.unicode_check_interned

        def fresh_string(text):
            # Create a new string object by decoding a bytes string.
            # Add a suffix to make sure that it's not interned, even if
            # the string is interned in the PYC file (Free Threading).
            return (text + ' suffix').encode().decode()

        s = fresh_string('hello')
        self.assertEqual(check_interned(s), SSTATE_NOT_INTERNED)

        s = fresh_string('long string unlikely to be used by Python')
        s = sys.intern(s)
        if support.Py_GIL_DISABLED:
            self.assertEqual(check_interned(s), SSTATE_INTERNED_IMMORTAL)
        else:
            self.assertEqual(check_interned(s), SSTATE_INTERNED_MORTAL)

        # 'x' is a singleton: immortal static interned string
        self.assertEqual(check_interned('x'), SSTATE_INTERNED_IMMORTAL_STATIC)

        # CRASHES check_interned(NULL)

    def test_is_ascii(self):
        """Test PyUnicode_IS_ASCII() macro"""
        is_ascii = _testcapi.unicode_is_ascii
        self.assertEqual(is_ascii('abc'), 1)
        self.assertEqual(is_ascii('\u20ac'), 0)
        # CRASHES is_ascii(NULL)

    def test_is_compact(self):
        """Test PyUnicode_IS_COMPACT() macro"""
        is_compact = _testcapi.unicode_is_compact
        self.assertEqual(is_compact('ascii'), 1)
        self.assertEqual(is_compact('latin1:\xe9'), 1)
        self.assertEqual(is_compact('bmp:\u20ac'), 1)
        self.assertEqual(is_compact('\U0010ffff'), 1)
        # str subclasses are not compact
        self.assertEqual(is_compact(Str('abc')), 0)
        self.assertEqual(is_compact(Str('\u20ac')), 0)

        # CRASHES is_compact(NULL)

    def test_is_compact_ascii(self):
        """Test PyUnicode_IS_COMPACT_ASCII() macro"""
        is_compact_ascii = _testcapi.unicode_is_compact_ascii
        self.assertEqual(is_compact_ascii('ascii'), 1)
        self.assertEqual(is_compact_ascii('latin1:\xe9'), 0)
        self.assertEqual(is_compact_ascii('bmp:\u20ac'), 0)
        self.assertEqual(is_compact_ascii('\U0010ffff'), 0)
        # str subclasses are not compact
        self.assertEqual(is_compact_ascii(Str('abc')), 0)
        self.assertEqual(is_compact_ascii(Str('\u20ac')), 0)

        # CRASHES is_compact_ascii(NULL)

    def test_unicode_equal(self):
        unicode_equal = _testlimitedcapi.unicode_equal

        def copy(text):
            return text.encode().decode()

        self.assertTrue(unicode_equal("", ""))
        self.assertTrue(unicode_equal("abc", "abc"))
        self.assertTrue(unicode_equal("abc", copy("abc")))
        self.assertTrue(unicode_equal("\u20ac", copy("\u20ac")))
        self.assertTrue(unicode_equal("\U0010ffff", copy("\U0010ffff")))

        self.assertFalse(unicode_equal("abc", "abcd"))
        self.assertFalse(unicode_equal("\u20ac", "\u20ad"))
        self.assertFalse(unicode_equal("\U0010ffff", "\U0010fffe"))

        # str subclass
        self.assertTrue(unicode_equal("abc", Str("abc")))
        self.assertTrue(unicode_equal(Str("abc"), "abc"))
        self.assertFalse(unicode_equal("abc", Str("abcd")))
        self.assertFalse(unicode_equal(Str("abc"), "abcd"))

        # invalid type
        for invalid_type in (b'bytes', 123, ("tuple",)):
            with self.subTest(invalid_type=invalid_type):
                with self.assertRaises(TypeError):
                    unicode_equal("abc", invalid_type)
                with self.assertRaises(TypeError):
                    unicode_equal(invalid_type, "abc")

        # CRASHES unicode_equal("abc", NULL)
        # CRASHES unicode_equal(NULL, "abc")

    def test_pyunicode_dump(self):
        try:
            ctypes.pythonapi._PyUnicode_Dump
        except AttributeError:
            self.skipTest("_PyUnicode_Dump not available")
        proc = assert_python_ok('-c', """
            import sys, ctypes
            _PyUnicode_Dump = ctypes.pythonapi._PyUnicode_Dump
            _PyUnicode_Dump.argtypes = [ctypes.py_object]
            _PyUnicode_Dump.restype = None
            PyUnicode_AsUTF8 = ctypes.pythonapi.PyUnicode_AsUTF8
            PyUnicode_AsUTF8.argtypes = [ctypes.py_object]
            PyUnicode_AsUTF8.restype = ctypes.c_char_p
            for s in (
                "ASCII parrot", "latin1 møøse",
                "UCS2 half‐a‐bee", "UCS4 \N{RABBIT}"
            ):
                print(s, flush=True)
                _PyUnicode_Dump(s)
                PyUnicode_AsUTF8(s)
                _PyUnicode_Dump(s)
                sys.stdout.flush()
        """.encode(), PYTHONIOENCODING='UTF-8')
        stdout = proc.out.decode().replace('\r', '')
        self.assertRegex(stdout, textwrap.dedent(r"""
            \A
            ASCII parrot\n
            ascii: len=12, data=[^\n]*\n
            ascii: len=12, data=[^\n]*\n
            latin1 møøse\n
            latin1: len=12, utf8=NULL \(0\), data=[^\n]*\n
            latin1: len=12, utf8=[^\n]* \(14\), data=[^\n]*\n
            UCS2 half‐a‐bee\n
            UCS2: len=15, utf8=NULL \(0\), data=[^\n]*\n
            UCS2: len=15, utf8=[^\n]* \(19\), data=[^\n]*\n
            UCS4 \N{RABBIT}\n
            UCS4: len=6, utf8=NULL \(0\), data=[^\n]*\n
            UCS4: len=6, utf8=[^\n]* \(9\), data=[^\n]*\n
            \Z
            """).strip().replace('\n', ''))


class PyUnicodeWriterTest(unittest.TestCase):
    def test_readonly_fsr(self):
        text = '日é\0😀\udcff'
        value = make_fsr(text)
        writer = self.create_writer(0)
        writer.write_str(value)
        self.assertEqual(writer.storage(), (len(text), -1))
        result = writer.finish()
        self.assertEqual(result, value)
        self.assertEqual(_testcapi.unicode_storage(result)[:4], (1, 1, 1, 0))
        self.assertEqual(_testcapi.unicode_storage(value)[-1], 0)
        for size in range(len(text) + 1):
            writer = self.create_writer(0)
            writer.write_str(value)
            self.assertEqual(writer.finish_with_size(size), text[:size])
        writer = self.create_writer(0)
        writer.write_str(value)
        writer.write_str(value)
        writer.write_ascii(b'!', 1)
        self.assertEqual(writer.finish(), text * 2 + '!')
        # Formatting a number may request byte offsets in a readonly writer.
        self.assertEqual('{}{:X}'.format(value, 0xab), text + 'AB')

    @support.nomemtest
    def test_readonly_fsr_allocation_failure(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import sys, _testcapi as api
            from test.test_capi.test_unicode import make_fsr
            text = '日é\0😀\udcff'
            value = make_fsr(text)
            remove = api.remove_mem_hooks
            for fail_at in range(8):
                writer = api.PyUnicodeWriter(0)
                writer.write_str(value)
                failed = False
                try:
                    api.set_nomemory(fail_at, fail_at + 1)
                    writer.write_ascii(b'!', 1)
                except MemoryError:
                    failed = True
                finally:
                    remove()
                if failed:
                    assert writer.storage() == (len(text), -1)
                writer.write_char(63)
                assert writer.finish() == text + ('' if failed else '!') + '?'
            writer = api.PyUnicodeWriter(0)
            writer.write_str(value)
            try:
                api.set_nomemory(0, 1)
                writer.finish()
            except MemoryError:
                pass
            else:
                raise AssertionError('FSR completion must allocate UTF-8')
            finally:
                remove()
        """))

    def test_utf8_storage(self):
        writer = self.create_writer(0)
        text = '日😀\udcff\0'
        writer.write_str(text)
        self.assertEqual(writer.storage(), (4, 11))
        writer.write_ascii(b'abc', 3)
        writer.write_char(ord('é'))
        writer.write_substring('x日本y', 1, 3)
        expected = text + 'abcé日本'
        self.assertEqual(writer.storage(),
                         (len(expected), len(expected.encode('utf-8', 'surrogatepass'))))
        self.assertEqual(writer.finish(), expected)

    def test_utf8_integer_writes(self):
        for number in (0, -12345, 2**2048, -(10**200)):
            writer = self.create_writer(0)
            writer.write_str('日\udcff:')
            writer.write_str(number)
            writer.write_ascii(b'/', 1)
            writer.write_repr(number)
            self.assertEqual(writer.storage(),
                             (len(f'日\udcff:{number}/{number}'),
                              len(f'日\udcff:{number}/{number}'.encode('utf-8', 'surrogatepass'))))
            self.assertEqual(writer.finish(), f'日\udcff:{number}/{number}')

    def test_utf8_writer_allocation_failures(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import _testcapi
            remove_hooks = _testcapi.remove_mem_hooks
            value = '日😀\udcff' * 20
            for fail_at in range(10):
                writer = _testcapi.PyUnicodeWriter(0)
                writer.write_str('é')
                failed = False
                try:
                    _testcapi.set_nomemory(fail_at, fail_at + 1)
                    writer.write_str(value)
                except MemoryError:
                    failed = True
                finally:
                    remove_hooks()
                writer.write_char(ord('!'))
                assert writer.finish() == 'é' + ('' if failed else value) + '!'
        """))

    def create_writer(self, size):
        # Test PyUnicodeWriter_Create()
        return _testcapi.PyUnicodeWriter(size)

    def test_basic(self):
        writer = self.create_writer(100)

        # test PyUnicodeWriter_WriteUTF8()
        writer.write_utf8(b'var', -1)

        # test PyUnicodeWriter_WriteChar()
        writer.write_char(ord('='))

        # test PyUnicodeWriter_WriteSubstring()
        writer.write_substring("[long]", 1, 5)
        # CRASHES writer.write_substring(NULL, 0, 0)

        # test PyUnicodeWriter_WriteStr()
        writer.write_str(" value ")
        # CRASHES writer.write_str(NULL)

        # test PyUnicodeWriter_WriteRepr()
        writer.write_repr("repr")

        # test PyUnicodeWriter_Finish()
        self.assertEqual(writer.finish(),
                         "var=long value 'repr'")

    def test_create(self):
        # Test PyUnicodeWriter_Create() with non-zero size
        s = 'Monty Python'

        # Preallocate the exact length. Use 2 writes to force the creation
        # of a buffer:
        #   1. Use the read-only optimization.
        #   2. Allocate a buffer of length character.
        # No resize needed in finish().
        writer = self.create_writer(len(s))
        writer.write_str(s[:5])
        self.assertEqual(writer.get_buffer(), (5, 127, True))
        writer.write_str(s[5:])
        self.assertEqual(writer.get_buffer(), (len(s), 127, False))
        self.assertEqual(writer.finish(), s)

        # Preallocate len(s)-1 characters. Use 3 writes:
        #   1. Use read-only optimization.
        #   2. Allocate a buffer of len-1 characters.
        #   3. Resize the buffer with overallocation.
        # finish() has to truncate the buffer.
        writer = self.create_writer(len(s) - 1)
        writer.write_str(s[:2])
        self.assertEqual(writer.get_buffer(), (2, 127, True))
        writer.write_str(s[2:5])
        self.assertEqual(writer.get_buffer(), (len(s) - 1, 127, False))
        writer.write_str(s[5:])
        self.assertGreater(writer.get_buffer()[0], len(s))
        self.assertEqual(writer.finish(), s)

    def test_str_subclass(self):
        # The read-only optimization must not return a str subclass
        class MyStr(str):
            def __str__(self):
                return self

        writer = self.create_writer(0)
        writer.write_str(MyStr('abc'))
        result = writer.finish()
        self.assertEqual(result, 'abc')
        self.assertIs(type(result), str)

    def test_repr(self):
        # Test PyUnicodeWriter_WriteRepr()
        writer = self.create_writer(0)
        writer.write_str('str=')
        writer.write_repr('abc')
        writer.write_str(' int=')
        writer.write_repr(123)
        writer.write_str(' none=')
        writer.write_repr_none()
        obj = object()
        writer.write_str(' obj=')
        writer.write_repr(obj)
        self.assertEqual(writer.finish(),
                         f"str='abc' int=123 none=None obj={obj!r}")

    def test_repr_null(self):
        writer = self.create_writer(0)
        writer.write_utf8(b'var=', -1)
        writer.write_repr(NULL)
        self.assertEqual(writer.finish(),
                         "var=<NULL>")

    def test_write_char(self):
        writer = self.create_writer(0)
        writer.write_char(0)
        writer.write_char(ord('$'))
        writer.write_char(0x20ac)
        writer.write_char(0x10_ffff)
        self.assertRaises(ValueError, writer.write_char, INVALID_CHAR)
        self.assertRaises(ValueError, writer.write_char, MAX_INVALID_CHAR)
        self.assertEqual(writer.finish(),
                         "\0$\u20AC\U0010FFFF")

        writer = self.create_writer(0)
        for ch in 'hello':
            writer.write_char(ord(ch))
        self.assertEqual(writer.finish(), 'hello')

    def test_utf8(self):
        writer = self.create_writer(0)
        writer.write_utf8(b"ascii", -1)
        writer.write_char(ord('-'))
        writer.write_utf8(b"latin1=\xC3\xA9", -1)
        writer.write_char(ord('-'))
        writer.write_utf8(b"euro=\xE2\x82\xAC", -1)
        writer.write_char(ord('.'))
        writer.write_utf8(NULL, 0)
        # CRASHES writer.write_utf8(NULL, 1)
        # CRASHES writer.write_utf8(NULL, -1)
        self.assertEqual(writer.finish(),
                         "ascii-latin1=\xE9-euro=\u20AC.")

    def test_ascii(self):
        # Test PyUnicodeWriter_WriteASCII()
        writer = self.create_writer(0)
        writer.write_ascii(b"Hello ", -1)
        writer.write_ascii(b"", 0)
        writer.write_ascii(NULL, 0)
        # CRASHES writer.write_ascii(NULL, 1)
        # CRASHES writer.write_ascii(NULL, -1)
        writer.write_ascii(b"Python! <truncated>", 6)
        self.assertEqual(writer.finish(), "Hello Python")

    def test_write_latin1(self):
        # Test _PyUnicodeWriter_WriteLatin1String()
        writer = self.create_writer(0)
        # Start with ASCII buffer
        writer.write_latin1(b"abc IGNORED", 3)
        writer.write_latin1(b"IGNORED", 0)
        # Change buffer kind to UCS-1
        writer.write_latin1(b"\xe9", 1)
        # Change buffer kind to UCS-2
        writer.write_str('[\u20ac]')
        writer.write_latin1(b"def\xa0", 4)
        # Change buffer kind to UCS-4
        writer.write_str('[\U0010ffff]')
        writer.write_latin1(b"ghi\xff.", 5)
        writer.write_latin1(b"IGNORED", 0)
        self.assertEqual(writer.finish(),
                         "abc\xe9[\u20ac]def\xa0[\U0010ffff]ghi\xff.")

    def test_invalid_utf8(self):
        writer = self.create_writer(0)
        with self.assertRaises(UnicodeDecodeError):
            writer.write_utf8(b"invalid=\xFF", -1)

    def test_recover_utf8_error(self):
        # Recover from PyUnicodeWriter_WriteUTF8() errors. A temporary write
        # changes the buffer kind to UCS-2 before raising UnicodeDecodeError.
        # Then, PyUnicodeWriter_Finish() has to change the buffer kind back to
        # ASCII.

        writer = self.create_writer(0)
        writer.write_utf8(b"value=", -1)

        # write fails with an invalid string
        with self.assertRaises(UnicodeDecodeError):
            writer.write_utf8(b"invalid\xFF", -1)
        with self.assertRaises(UnicodeDecodeError):
            s = "truncated\u20AC".encode()
            writer.write_utf8(s, len(s) - 1)
        with self.assertRaises(UnicodeDecodeError):
            # Change buffer kind to UCS-2 then raise UnicodeDecodeError
            s = "\u20AC\u20AC".encode()
            writer.write_utf8(s, len(s) - 1)

        writer.write_utf8(b"valid", -1)
        self.assertEqual(writer.finish(), "value=valid")

    def test_decode_utf8(self):
        # test PyUnicodeWriter_DecodeUTF8Stateful()
        writer = self.create_writer(0)
        writer.decodeutf8stateful(b"ign\xFFore", -1, b"ignore")
        writer.write_char(ord('-'))
        writer.decodeutf8stateful(b"replace\xFF", -1, b"replace")
        writer.write_char(ord('-'))

        # incomplete trailing UTF-8 sequence
        writer.decodeutf8stateful(b"incomplete\xC3", -1, b"replace")

        writer.decodeutf8stateful(NULL, 0, b"replace")
        # CRASHES writer.decodeutf8stateful(NULL, 1, b"replace")
        # CRASHES writer.decodeutf8stateful(NULL, -1, b"replace")
        with self.assertRaises(UnicodeDecodeError):
            writer.decodeutf8stateful(b"default\xFF", -1, NULL)

        self.assertEqual(writer.finish(),
                         "ignore-replace\uFFFD-incomplete\uFFFD")

    def test_decode_utf8_consumed(self):
        # test PyUnicodeWriter_DecodeUTF8Stateful() with consumed
        writer = self.create_writer(0)

        # valid string
        consumed = writer.decodeutf8stateful(b"text", -1, b"strict", True)
        self.assertEqual(consumed, 4)
        writer.write_char(ord('-'))

        # non-ASCII
        consumed = writer.decodeutf8stateful(b"\xC3\xA9-\xE2\x82\xAC", 6, b"strict", True)
        self.assertEqual(consumed, 6)
        writer.write_char(ord('-'))

        # invalid UTF-8 (consumed is 0 on error)
        with self.assertRaises(UnicodeDecodeError):
            writer.decodeutf8stateful(b"invalid\xFF", -1, b"strict", True)

        # ignore error handler
        consumed = writer.decodeutf8stateful(b"more\xFF", -1, b"ignore", True)
        self.assertEqual(consumed, 5)
        writer.write_char(ord('-'))

        # incomplete trailing UTF-8 sequence
        consumed = writer.decodeutf8stateful(b"incomplete\xC3", -1, b"ignore", True)
        self.assertEqual(consumed, 10)
        writer.write_char(ord('-'))

        consumed = writer.decodeutf8stateful(NULL, 0, b"replace", True)
        self.assertEqual(consumed, 0)
        # CRASHES writer.decodeutf8stateful(NULL, 1, b"replace", True)
        # CRASHES writer.decodeutf8stateful(NULL, -1, b"replace", True)
        consumed = writer.decodeutf8stateful(b"default\xC3", -1, NULL, True)
        self.assertEqual(consumed, 7)

        self.assertEqual(writer.finish(), "text-\xE9-\u20AC-more-incomplete-default")

    def test_widechar(self):
        # Test PyUnicodeWriter_WriteWideChar()
        if SIZEOF_WCHAR_T == 2:
            encoding = 'utf-16le' if sys.byteorder == 'little' else 'utf-16be'
        elif SIZEOF_WCHAR_T == 4:
            encoding = 'utf-32le' if sys.byteorder == 'little' else 'utf-32be'

        writer = self.create_writer(0)
        writer.write_widechar("latin1=\xE9".encode(encoding))
        writer.write_char(ord("-"))
        writer.write_widechar("euro=\u20AC".encode(encoding))
        writer.write_char(ord("-"))
        writer.write_widechar("max=\U0010ffff".encode(encoding))
        writer.write_char(ord("-"))
        writer.write_widechar("zeroes=".encode(encoding).ljust(SIZEOF_WCHAR_T * 10, b'\0'),
                              10)
        writer.write_char(ord('.'))

        if SIZEOF_WCHAR_T == 4:
            invalid = (b'\x00\x00\x11\x00' if sys.byteorder == 'little' else
                       b'\x00\x11\x00\x00')
            with self.assertRaises(ValueError):
                writer.write_widechar("invalid=".encode(encoding) + invalid)
        writer.write_widechar(b'', -5)
        writer.write_widechar(NULL, 0)
        # CRASHES writer.write_widechar(NULL, 1)
        # CRASHES writer.write_widechar(NULL, -1)

        self.assertEqual(writer.finish(),
                         "latin1=\xE9-euro=\u20AC-max=\U0010ffff-zeroes=\0\0\0.")

    def test_ucs4(self):
        # Test PyUnicodeWriter_WriteUCS4()
        encoding = 'utf-32le' if sys.byteorder == 'little' else 'utf-32be'

        writer = self.create_writer(0)
        writer.write_ucs4("ascii IGNORED".encode(encoding), 5)
        writer.write_char(ord("-"))
        writer.write_ucs4("latin1=\xe9".encode(encoding))
        writer.write_char(ord("-"))
        writer.write_ucs4("euro=\u20ac".encode(encoding))
        writer.write_char(ord("-"))
        writer.write_ucs4("max=\U0010ffff".encode(encoding))
        writer.write_char(ord("."))
        self.assertEqual(writer.finish(),
                         "ascii-latin1=\xE9-euro=\u20AC-max=\U0010ffff.")

        # Test some special characters
        writer = self.create_writer(0)
        # Lone surrogate character
        writer.write_ucs4("lone\uDC80".encode(encoding, 'surrogatepass'))
        writer.write_char(ord("-"))
        # Surrogate pair
        writer.write_ucs4("pair\uD83D\uDC0D".encode(encoding, 'surrogatepass'))
        writer.write_char(ord("-"))
        writer.write_ucs4("null[\0]".encode(encoding), 7)
        invalid = (b'\x00\x00\x11\x00' if sys.byteorder == 'little' else
                   b'\x00\x11\x00\x00')
        with self.assertRaises(ValueError):
            writer.write_ucs4("invalid".encode(encoding) + invalid)
        writer.write_ucs4(NULL, 0)
        # CRASHES writer.write_ucs4(NULL, 1)
        self.assertEqual(writer.finish(),
                         "lone\udc80-pair\ud83d\udc0d-null[\x00]")

        # UTF-8 storage cannot represent out-of-range UCS-4 code points.
        # Reject them before writing anything, in debug and release builds.
        writer = self.create_writer(0)
        writer.write_str('prefix')
        for invalid_char in (INVALID_CHAR, MAX_INVALID_CHAR):
            with self.subTest(invalid_char=invalid_char):
                ucs4_char = invalid_char.to_bytes(4, byteorder=sys.byteorder)
                self.assertRaises(ValueError, writer.write_ucs4, ucs4_char)
                self.assertRaises(ValueError, writer.write_ucs4,
                                  'valid'.encode(encoding) + ucs4_char)
        self.assertEqual(writer.finish(), 'prefix')

        # Invalid size
        writer = self.create_writer(0)
        with self.assertRaises(ValueError):
            writer.write_ucs4("text".encode(encoding), -1)
        self.assertRaises(ValueError, writer.write_ucs4, b'', -1)
        self.assertRaises(ValueError, writer.write_ucs4, NULL, -1)

    def test_substring_empty(self):
        writer = self.create_writer(0)
        writer.write_substring("abc", 1, 1)
        self.assertEqual(writer.finish(), '')

    def test_singletons(self):
        for size in (0, 123):
            with self.subTest(size=size):
                # PyUnicodeWriter_Finish() returns the empty string singleton
                # if no character has been written.
                writer = self.create_writer(size)
                writer.write_utf8(b'utf8', 0)
                writer.write_ascii(b'ascii', 0)
                writer.write_widechar(b'wstr', 0)
                writer.write_ucs4(b'ucs4', 0)
                writer.write_substring('text', 2, 2)
                self.assertEqual(writer.get_buffer(), (None, 127, False))
                self.assertIs(writer.finish(), '')

        for size in (0, 123):
            for ch in range(256):
                with self.subTest(size=size, ch=ch):
                    ch = chr(ch)
                    maxchar = (255 if ord(ch) >= 128 else 127)

                    # PyUnicodeWriter_WriteChar(ch) uses the read-only
                    # optimization with the character singleton if ch is a
                    # Latin1 character and no buffer was allocated yet.
                    writer = self.create_writer(size)
                    writer.write_char(ord(ch))
                    self.assertEqual(writer.get_buffer(),
                                     (len(ch.encode()), maxchar, True))
                    self.assertIs(writer.finish(), ch)

                    # PyUnicodeWriter_Finish() replaces the buffer with the
                    # singleton. Use PyUnicodeWriter_WriteSubstring() to avoid
                    # the read-only buffer optimization.
                    writer = self.create_writer(size)
                    writer.write_substring('xxx' + ch + 'y', 3, 4)
                    self.assertEqual(writer.get_buffer(),
                                     (size or len(ch.encode()), maxchar, False))
                    self.assertIs(writer.finish(), ch)

    @unittest.skipUnless(support.Py_DEBUG, 'need debug build (Py_DEBUG)')
    def test_detect_overflow(self):
        # Test detection of buffer overflow
        code = textwrap.dedent('''
            from test.support import SuppressCrashReport
            import _testinternalcapi

            SuppressCrashReport().__enter__()
            _testinternalcapi.unicodewriter_overflow()
        ''')
        proc = assert_python_failure('-c', code)
        self.assertIn(b'Buffer overflow detected in PyUnicodeWriter', proc.err)
        # Do not test the position value since it depends on the overallocation
        # strategy which depends on the operating system
        self.assertIn(f'at position '.encode(), proc.err)

    @support.nomemtest
    def test_memory_error(self):
        # Inject MemoryError in PyUnicodeWriter_WriteStr()
        writer = self.create_writer(0)
        writer.write_utf8(b"start", -1)
        self.assertEqual(writer.get_buffer(), (5, 127, False))
        with self.assertRaises(MemoryError):
            with support.inject_memory_error_cm():
                # Resize the internal str object
                writer.write_str("s" * 1024)
        writer.write_str(" end")
        self.assertEqual(writer.finish(), "start end")

        # Inject MemoryError in PyUnicodeWriter_Finish(). Use write_utf8() to
        # allocate a buffer of 1024 character. finish() needs to truncate the
        # buffer to 3 characters.
        writer = self.create_writer(1024)
        writer.write_utf8(b"abc", -1)
        self.assertEqual(writer.get_buffer(), (1024, 127, False))
        with self.assertRaises(MemoryError):
            with support.inject_memory_error_cm():
                writer.finish()

    def test_change_kind(self):
        writer = self.create_writer(0)

        # Create an ASCII buffer
        writer.write_str('ascii ')
        self.assertEqual(writer.get_buffer()[1], 127)

        # Change the buffer to UCS1
        writer.write_str('latin1:\xe9 ')
        self.assertEqual(writer.get_buffer()[1], 255)

        # Change the buffer to UCS2
        writer.write_str('ucs2:\u20ac ')
        self.assertEqual(writer.get_buffer()[1], 0xffff)

        # Change the buffer to UCS4
        writer.write_str('ucs4:\U0010ffff')
        self.assertEqual(writer.get_buffer()[1], 0x10_ffff)

        self.assertEqual(writer.finish(),
                         'ascii latin1:\xe9 ucs2:\u20ac ucs4:\U0010ffff')

    def test_readonly_optim(self):
        # Read-only optimization: if the first and only write is a Python str
        # object and no buffer was allocated yet, return the object unchanged
        unique_string = 'unique string'
        expected = (len(unique_string), 127, True)
        for size in (0, 123):
            with self.subTest(size=size):
                # PyUnicodeWriter_WriteStr() optimization
                writer = self.create_writer(size)
                writer.write_str(unique_string)
                self.assertEqual(writer.get_buffer(), expected)
                self.assertIs(writer.finish(), unique_string)

                # PyUnicodeWriter_WriteSubstring() optimization
                writer = self.create_writer(size)
                writer.write_substring(unique_string, 0, len(unique_string))
                self.assertEqual(writer.get_buffer(), expected)
                self.assertIs(writer.finish(), unique_string)

                # PyUnicodeWriter_WriteStr() optimization
                class MyStr:
                    def __str__(self):
                        return unique_string
                writer = self.create_writer(size)
                writer.write_str(MyStr())
                self.assertEqual(writer.get_buffer(), expected)
                self.assertIs(writer.finish(), unique_string)

                # PyUnicodeWriter_WriteRepr() optimization
                class MyRepr:
                    def __repr__(self):
                        return unique_string
                writer = self.create_writer(size)
                writer.write_repr(MyRepr())
                self.assertEqual(writer.get_buffer(), expected)
                self.assertIs(writer.finish(), unique_string)

    def test_readonly_optim_large_int(self):
        # Read-only optimization in _PyLong_FormatWriter() for large integer:
        # use _pylong.int_to_decimal_string() result as a read-only string.
        # See pylong_int_to_decimal_string().

        self.addCleanup(sys.set_int_max_str_digits,
                        sys.get_int_max_str_digits())
        sys.set_int_max_str_digits(0)

        # _PyLong_FormatWriter() calls _pylong.int_to_decimal_string() for
        # integer with Py_SIZE() > 1000.
        large_int = 1 << (sys.int_info.bits_per_digit * 1020)
        large_int_str = str(large_int)
        expected = (len(large_int_str), 127, True)

        for size in (0, 123):
            with self.subTest(size=size):
                # Test PyUnicodeWriter_WriteStr()
                writer = self.create_writer(size)
                writer.write_str(large_int)
                self.assertEqual(writer.get_buffer(), expected)
                self.assertEqual(writer.finish(), large_int_str)

                # Test PyUnicodeWriter_WriteRepr()
                writer = self.create_writer(size)
                writer.write_repr(large_int)
                self.assertEqual(writer.get_buffer(), expected)
                self.assertEqual(writer.finish(), large_int_str)

    def test_finish_with_size(self):
        # Test _PyUnicodeWriter_FinishWithSize(). Truncate text requires
        # to change the buffer kind.
        text = 'a\xff\u20ac\U0010ffff'
        expected = (0x10ffff, False)  # do not test the buffer size
        for size in range(len(text) + 1):
            writer = self.create_writer(0)
            writer.write_utf8(text.encode(), -1)
            self.assertEqual(writer.get_buffer()[1:], expected)
            self.assertEqual(writer.finish_with_size(size), text[:size])

        # CRASHES writer.finish_with_size(len(text) + 1)


# Test PyUnicodeWriter_Format()
@unittest.skipIf(ctypes is None, 'need ctypes')
class PyUnicodeWriterFormatTest(unittest.TestCase):
    def test_readonly_utf8_append(self):
        text = '日\udcff😀'.encode('utf-8', 'surrogatepass').decode('utf-8', 'surrogatepass')
        writer = self.create_writer(0)
        writer.set_overallocate(False)
        writer.write_str(text)
        self.assertIs(writer.finish(), text)
        writer = self.create_writer(0)
        writer.set_overallocate(False)
        writer.write_str(text)
        writer.write_str(123)
        writer.write_str('abc')
        self.assertEqual(writer.storage(), (9, 16))
        self.assertEqual(writer.finish(), text + '123abc')

    def test_utf8_reserve_allocation_failure(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok('-c', textwrap.dedent(r"""
            import ctypes
            import _testcapi
            prepare_utf8 = ctypes.pythonapi._PyUnicodeWriter_PrepareUTF8
            prepare_utf8.argtypes = (ctypes.c_void_p, ctypes.c_ssize_t)
            prepare_utf8.restype = ctypes.c_int
            remove_hooks = _testcapi.remove_mem_hooks
            for fail_at in range(16):
                writer = _testcapi.PyUnicodeWriter(0)
                writer.set_overallocate(False)
                writer.write_str('日\udcff😀')
                pointer = writer.get_pointer()
                try:
                    _testcapi.set_nomemory(fail_at, fail_at + 1)
                    prepare_utf8(pointer, 100)
                except (MemoryError, ctypes.ArgumentError):
                    # ctypes can wrap allocation failure in argument conversion.
                    pass
                finally:
                    remove_hooks()
                prepare_utf8(pointer, 100)
                assert writer.storage() == (3, 10)
                writer.write_str(123)
                assert writer.finish() == '日\udcff😀123'
        """))

    def test_utf8_numeric_format(self):
        from ctypes import c_int, c_uint
        writer = self.create_writer(0)
        writer.write_str('日\udcff:')
        self.writer_format(writer, b'%08d/%08x/%-6d',
                           c_int(-123), c_uint(42), c_int(7))
        self.assertEqual(writer.storage()[1] - writer.storage()[0], 4)
        self.assertEqual(writer.finish(), '日\udcff:-0000123/0000002a/7     ')

    def test_utf8_format_rollback(self):
        writer = self.create_writer(0)
        writer.write_str('日\udcff')
        with self.assertRaises(ValueError):
            self.writer_format(writer, b'%s\xff', '😀'.encode())
        writer.write_str('é')
        self.assertEqual(writer.finish(), '日\udcffé')

    def create_writer(self, size):
        return _testcapi.PyUnicodeWriter(size)

    def writer_format(self, writer, *args):
        from ctypes import c_char_p, pythonapi, c_int, c_void_p
        _PyUnicodeWriter_Format = getattr(pythonapi, "PyUnicodeWriter_Format")
        _PyUnicodeWriter_Format.argtypes = (c_void_p, c_char_p,)
        _PyUnicodeWriter_Format.restype = c_int

        if _PyUnicodeWriter_Format(writer.get_pointer(), *args) < 0:
            raise ValueError("PyUnicodeWriter_Format failed")

    def test_format(self):
        from ctypes import c_int
        writer = self.create_writer(0)
        self.writer_format(writer, b'%s %i', b'abc', c_int(123))
        writer.write_char(ord('.'))
        self.assertEqual(writer.finish(), 'abc 123.')

    def test_recover_error(self):
        # test recovering from PyUnicodeWriter_Format() error
        writer = self.create_writer(0)
        self.writer_format(writer, b"%s ", b"Hello")

        # PyUnicodeWriter_Format() fails with an invalid format string
        with self.assertRaises(ValueError):
            self.writer_format(writer, b"%s\xff", b"World")

        # Retry PyUnicodeWriter_Format() with a valid format string
        self.writer_format(writer, b"%s.", b"World")

        self.assertEqual(writer.finish(), 'Hello World.')

    def test_recheck_maxchar(self):
        # PyUnicodeWriter_Format() changes buffer kind to UCS-2 before raising
        # an exception. Then, PyUnicodeWriter_Finish() has to change the buffer
        # kind back to ASCII.
        from ctypes import py_object

        class StrError:
            def __str__(self):
                raise RuntimeError("bug")

        writer = self.create_writer(0)
        # Allocate ASCII buffer
        writer.write_str('ascii')

        obj = StrError()
        ucs2_utf8 = '\u20ac'.encode()
        with self.assertRaises(RuntimeError):
            # Change buffer kind to UCS-2, but then raise RuntimeError
            self.writer_format(writer, b"%s%S", ucs2_utf8, py_object(obj))

        writer.write_str('.')
        self.assertEqual(writer.finish(), 'ascii.')

    def test_readonly_optim(self):
        # Read-only optimization: if the first and only write is a Python str
        # object and no buffer was allocated yet, return the object unchanged
        from ctypes import py_object

        unique_string = 'unique string'
        for format in (b'%S', b'%U'):
            with self.subTest(format=format):
                writer = self.create_writer(0)
                self.writer_format(writer, format, py_object(unique_string))
                self.assertIs(writer.finish(), unique_string)

        class MyStr:
            def __str__(self):
                return unique_string
        writer = self.create_writer(0)
        self.writer_format(writer, b'%S', py_object(MyStr()))
        self.assertIs(writer.finish(), unique_string)

        class MyRepr:
            def __repr__(self):
                return unique_string
        writer = self.create_writer(0)
        self.writer_format(writer, b'%R', py_object(MyRepr()))
        self.assertIs(writer.finish(), unique_string)


# TODO: Add tests to the following codec functions:
# - PyUnicode_AsASCIIString
# - PyUnicode_AsCharmapString
# - PyUnicode_AsEncodedString
# - PyUnicode_AsLatin1String
# - PyUnicode_AsMBCSString
# - PyUnicode_AsRawUnicodeEscapeString
# - PyUnicode_AsUTF16String
# - PyUnicode_AsUTF32String
# - PyUnicode_AsUTF8String
# - PyUnicode_AsUnicodeEscapeString
# - PyUnicode_BuildEncodingMap
# - PyUnicode_Decode
# - PyUnicode_DecodeASCII
# - PyUnicode_DecodeCharmap
# - PyUnicode_DecodeCodePageStateful
# - PyUnicode_DecodeFSDefault
# - PyUnicode_DecodeFSDefaultAndSize
# - PyUnicode_DecodeLatin1
# - PyUnicode_DecodeLocale
# - PyUnicode_DecodeLocaleAndSize
# - PyUnicode_DecodeMBCS
# - PyUnicode_DecodeMBCSStateful
# - PyUnicode_DecodeRawUnicodeEscape
# - PyUnicode_DecodeUTF16
# - PyUnicode_DecodeUTF16Stateful
# - PyUnicode_DecodeUTF32
# - PyUnicode_DecodeUTF32Stateful
# - PyUnicode_DecodeUTF7
# - PyUnicode_DecodeUTF7Stateful
# - PyUnicode_DecodeUTF8
# - PyUnicode_DecodeUTF8Stateful
# - PyUnicode_DecodeUnicodeEscape
# - PyUnicode_EncodeCodePage
# - PyUnicode_EncodeFSDefault
# - PyUnicode_EncodeLocale
# - PyUnicode_FSConverter
# - PyUnicode_FSDecoder
# - PyUnicode_FromEncodedObject
# - PyUnicode_Splitlines

# TODO: Add tests to the following character functions:
# - Py_UNICODE_ISALNUM
# - Py_UNICODE_ISALPHA
# - Py_UNICODE_ISDECIMAL
# - Py_UNICODE_ISDIGIT
# - Py_UNICODE_ISLINEBREAK
# - Py_UNICODE_ISLOWER
# - Py_UNICODE_ISNUMERIC
# - Py_UNICODE_ISPRINTABLE
# - Py_UNICODE_ISSPACE
# - Py_UNICODE_ISTITLE
# - Py_UNICODE_ISUPPER
# - Py_UNICODE_TODECIMAL
# - Py_UNICODE_TODIGIT
# - Py_UNICODE_TOLOWER
# - Py_UNICODE_TONUMERIC
# - Py_UNICODE_TOTITLE
# - Py_UNICODE_TOUPPER

# TODO: Maybe add tests to the following less important functions:
# - PyUnicode_1BYTE_DATA
# - PyUnicode_2BYTE_DATA
# - PyUnicode_4BYTE_DATA
# - PyUnicode_DATA
# - PyUnicode_IS_READY
# - PyUnicode_READY
# - Py_UNICODE_HIGH_SURROGATE
# - Py_UNICODE_IS_HIGH_SURROGATE
# - Py_UNICODE_IS_LOW_SURROGATE
# - Py_UNICODE_IS_SURROGATE
# - Py_UNICODE_JOIN_SURROGATES
# - Py_UNICODE_LOW_SURROGATE


if __name__ == "__main__":
    unittest.main()
