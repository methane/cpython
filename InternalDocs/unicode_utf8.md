# Unicode UTF-8 storage

Normal completed strings have a compact UTF-8 payload. Valid UTF-8 input is
validated and copied directly, without an intermediate FSR. Invalid input uses
the existing decoder and error handlers before finalizing into UTF-8 storage.
ASCII keeps the existing small header and shares its payload with fixed-width
readers. Non-ASCII uses
`PyCompactUnicodeObject`, followed by `utf8_length` bytes and a terminating NUL.
Lengths exposed to Python and the C API still count code points.

The payload is UTF-8 with surrogatepass: every surrogate is a separate three-byte
sequence, including adjacent high/low surrogates. `has_surrogates` records content,
not whether the value originated in a surrogateescape decoder. Strict UTF-8
exports reject these strings. Concatenation never combines surrogate pairs.

## Position index

Code point offsets are converted to byte offsets with a position index, built
on first use, modelled on PyPy's. For every 64 code points it stores the byte
offset of the first one and sixteen one-byte distances, one for every fourth
code point: 24 bytes per 64 code points on 64-bit builds. `unicode_utf8_offset()`
(index to byte) is a table lookup and at most three steps. For
`unicode_utf8_charpos()` (byte to index) the index also stores the number of
the entry that contains every 256th byte (8 bytes per 256 bytes): the entry of
a byte offset is that one or one of the next four, and the code point is found
in its sixteen distances without a loop. The index is not built for positions
within 64 code points of either end, which are found by scanning, so short
strings and accesses such as `s[0]`, `s[-1]` or `s[:10]` never build an index.
Once it exists it is used for every position. ASCII strings need none. If the
index cannot be allocated the string is scanned; no error is reported.

Indexing, slicing (including stepped slices), searches, counts and prefix or
suffix matching with `start` or `end`, the returned positions of searches,
iterator `__setstate__`, `PyUnicode_ReadChar()` and `PyUnicode_READ_CHAR()` use
the index. None of them creates a FSR.

The object has one pointer slot for a secondary representation. For UTF-8
storage it holds NULL, the FSR, or the index with the low bit set; the index
then owns the FSR pointer. The slot only changes NULL -> FSR -> index or
NULL -> index, with a compare-and-exchange (a thread that loses a race frees its
own work), and nothing is freed before the object is destroyed, so readers stay
valid. No lock is taken: `PyUnicode_READ_CHAR()` and `PyUnicode_DATA()` must
neither detach the thread state nor suspend a critical section of the caller. Use
`_PyUnicode_CacheState()` to test which caches exist.

The `re` module does not create a FSR either. `_sre` has two engines, the
instantiations of `sre_lib.h`. ASCII strings and bytes-like objects are matched
by the UCS1 engine. Every other string is matched by the UTF-8 engine, whose
positions are byte offsets of code point boundaries and which decodes the
characters it reads. An FSR-primary subject is encoded once, by the first
match, and its UTF-8 copy is kept (see
[Construction and compatibility](#construction-and-compatibility)).
Code point indexes are converted at the Python boundary only, with
the position index: `pos` and `endpos` when a search starts
(`_PyUnicode_UTF8OffsetFromIndex()`), and the positions returned by
`Match.start()`, `end()`, `span()` and `regs`
(`_PyUnicode_UTF8IndexFromOffset()`). A `Match` of the UTF-8 engine keeps byte
offsets and converts them lazily: most matches are only used to get substrings,
which are sliced by byte offsets (`_PyUnicode_UTF8Slice()`). Inside the engine
only distances of more than 8 characters, as in `.{100}`, use the index.

## Fixed-width access

`kind` records the required PEP 393 element width without allocating. `fsr` is
initially NULL, except for statically allocated Latin-1 singletons, which have a
static one-byte view. `_PyUnicode_GetFSROrFatal()` allocates a terminated array and
publishes it only after completion, without a lock (see above).
A published view is retained until destruction.

The FSR is only created for consumers that need a pointer to fixed-width data:
`PyUnicode_DATA()` and the typed data macros. The charmap codec reads its
decoding table this way on purpose: the table is a long-lived string that is
read by index on every call.

`PyUnicode_DATA()` (macro and exported function) and the typed data macros
call `Py_FatalError()` if FSR allocation fails. These
legacy accessors do not require callers to handle a new allocation-failure
return value. `PyUnicode_ReadChar()` and `PyUnicode_READ_CHAR()`
read an existing FSR and otherwise the UTF-8 data. `PyUnicode_READ()` itself still operates on a
caller-supplied array.

Extensions can use two experimental, read-only APIs from `Python.h` (outside
the Limited API), without depending on the object's layout:

* `_PyUnicode_Export(str, formats, &view)` returns an already available format,
  with UTF-8 preferred over FSR whenever requested. It never materializes or
  converts a representation. A matching UTF-8 cache on an FSR-primary object
  counts as available; hashing such an object, or matching it with `re`, can
  therefore change the selected format. Unsupported requests raise `BufferError`.
* `_PyUnicodeUTF8View_Init(&view, str)` retains existing UTF-8 storage or owns a
  temporary surrogatepass encoding of an FSR-only string. It never fills the
  string's UTF-8 cache. Clear releases the owner and invalidates the pointer.

The first uses `Py_buffer` and `PyBuffer_Release()`. The view retains the
string, is read-only, and counts bytes in `len`; divide by `itemsize` for the
FSR code point count. The UTF-8
view also retains its owner, so neither view requires the caller to keep
a separate string reference. `_PyUnicode_Next()` remains an allocation-free
sequential API whose caller does keep the string alive.

Both APIs preserve lone surrogates and surrogate pairs without
combining them. `PyUnicode_AsUTF8AndSize()` still provides strict UTF-8 and
rejects surrogates. The new view APIs are experimental and report errors to the
caller, including allocation failure, without invoking the fatal legacy path.

Hashing, equality, ordering, UTF-8 output, concatenation, and ordinary and virtual
iteration consume the primary payload without generating a FSR. Hashing uses
surrogatepass bytes for both storage forms. Non-ASCII hashes can therefore differ
from earlier releases. ASCII hashes retain their correspondence with bytes.
Algorithms without a native path acquire a FSR before their fixed-width loops.

`str.count` and `str.replace` search the encoded bytes directly. Nonempty UTF-8
patterns can only match at code point boundaries, including surrogatepass
sequences. Count bounds are converted from code point offsets to byte offsets;
empty patterns count code point boundaries. Replacement inserts empty-pattern
matches only between code points and recomputes the result's character width
and surrogate flag. ASCII single-character replacement keeps its in-place
byte-copy specialization within the shared replacement implementation.

The native UTF-8 paths also cover containment, forward/reverse searches,
prefix/suffix matching and removal, contiguous slices, explicit-separator and
whitespace splitting, partitioning, line splitting, stripping, joining,
repetition, padding, zero filling, and tab expansion. Bounded searches translate
character offsets to byte boundaries; returned indices count code points.
Suffix operations locate boundaries from the end when that is closer.
Operations given explicit character offsets (slices, and searches, counts and
prefix/suffix matching with `start` or `end`) locate the boundaries with the
position index, so repeated calls at increasing offsets do not rescan the UTF-8
payload. A UTF-8 string is always
processed as UTF-8, whether or not a FSR has been cached; the fixed-width paths
of those operations only serve FSR-primary strings. Search needles are read
sequentially or through a UTF-8 view, without materializing their FSR.

UTF-8 search, explicit-separator split/partition, replacement and tab expansion use
a UTF-8 view: existing storage is retained, while FSR-only inputs
are encoded into temporary owned bytes with surrogatepass. Cleanup is shared,
and the temporary encoding never populates the string's UTF-8 cache.
This removes character-width dispatch and widening from these algorithms.
Operations without an existing-FSR path pay for encoding FSR-primary inputs
on each call; they are compatibility paths, and can be slower than their former
fixed-width implementations. Containment, `find`, `rfind`, `index`, `rindex`
and `count`, which are commonly repeated on one string, instead search the
UTF-8 copy of an FSR-primary string (see below), which stays cached. The
substring search is only instantiated for bytes: `PyUnicode_FindChar()`, tab
detection and strip sets read the characters of an FSR in a plain loop.

Character predicates (`isalpha`, `isalnum`, `isspace`, `isdecimal`, `isdigit`,
`isnumeric`, `islower`, `isupper`, `istitle`, and `isprintable`) decode sequentially
without allocating or consulting an FSR cache. `isascii`, `isidentifier`,
length, iteration, comparisons, hashing and UTF-8 output already have native
paths. Case conversion uses one loop over the same sequential reader for both
representations and writes mapped code points into a temporary UTF-8 buffer.
Final sigma copies the reader to look backward and forward through the original
code points, preserving case-ignorable context. `repr` computes the size of its
result, then writes escapes and printable characters into it. Comparison uses byte ordering for two primary UTF-8
strings and a common sequential reader otherwise. Strip shares its UTF-8 loop
across storage types. Join, padding and repeat allocate a compact UTF-8 result
and copy bytes directly; the width and surrogate flag of the result always
describe the copied bytes, because the kind of an FSR-primary string may be
overestimated and its UTF-8 copy may be stale.

UnicodeWriter only accumulates UTF-8/surrogatepass bytes. `pos` counts code
points, while `utf8_pos` and `utf8_size` count bytes. The private direct-write API
is `_PyUnicodeWriter_PrepareUTF8(writer, additional_bytes)`, followed by writing
at `_PyUnicodeWriter_UTF8Data(writer)` and committing complete code points with
`_PyUnicodeWriter_AdvanceUTF8(writer, bytes_written, codepoints_written)`.
The pointer is valid only until the next reserve or append. Integer decimal and
base-2/8/16 conversion use it directly, with equal byte and character counts.
Printf-style signs and padding also write to this buffer. Finish inspects UTF-8
leading bytes for the character-width and surrogate metadata, then copies the
already validated bytes into the final compact string.

The JSON scanner and JSON escaping use bounded, unaligned-safe word scans to
find quotes, escapes and control characters. A string without escapes is then
created from its bytes in the document with `_PyUnicode_UTF8Slice()`, which
does not validate them again. Escaping copies unchanged runs in bulk and makes
a single pass: it reserves the longest possible output for 256 bytes of the
input at a time. Positions in the document are converted with the position
index; an FSR-primary document is first copied into a UTF-8 string.

The fixed-width Writer fields and `Prepare`, `PrepareKind`, and `InitWithBuffer`
APIs have been removed. Numeric formatting (including locale grouping),
translation, UTF-7/8/16/32, ASCII, escape, charmap, and CJK decoders now write
UTF-8. Wide-character and UCS-4 appends encode input arrays directly, and
substring appends copy a byte range of a UTF-8 string without constructing a
temporary string.
Decoder error positions and consumed counts still refer to input bytes.
The separate `wchar_t` decoding API retains its required fixed-width output.

A sole exact primary string may be retained read-only to preserve result
identity. A sole FSR input may also be retained until the next write or finish,
but finishing encodes it into a UTF-8 primary result. Preparing a subsequent
write copies or encodes retained contents into owned storage; allocation failure
leaves those contents intact. Writer buffers never use FSR-primary storage.
Extensions using the removed private layout or preparation APIs must migrate
to byte writes.

The byte-oriented methods preserve existing ASCII
specializations where applicable. Impossible matches are rejected using length
and known character-width metadata before scanning either payload.

## Construction and compatibility

`PyUnicode_New()` returns an FSR-primary string (inline for ASCII, separately
allocated for non-ASCII). This form exists only for compatibility with code
that fills a new string in place; everywhere else the FSR is a read-only cache
created on demand. Completed constructors and Writer results convert to compact
UTF-8. `PyUnicode_FromKindAndData()` encodes its input directly into UTF-8;
`PyUnicode_FromWideChar()` uses the UTF-8 writer. A 16-bit `wchar_t` input
combines valid surrogate pairs, while UCS2 input preserves individual surrogates.
Copies and subclasses of FSR construction buffers also encode to UTF-8;
subclasses retain separately allocated UTF-8 data. Slices finalized from FSR
use the same eager conversion. Lazy UTF-8 construction is a separate experiment
and is not part of this branch.

`PyUnicode_WriteChar`, `PyUnicode_Fill`, and `PyUnicode_CopyCharacters` only
accept an FSR-primary string, that is, a `PyUnicode_New()` construction buffer.
They abort on a non-ASCII UTF-8 primary string: its FSR is a read-only cache
and is never written. Raw `PyUnicode_WRITE()` cannot notify the
object of a write and must only target a `PyUnicode_New()` construction buffer.

The `utf8` cache of a non-ASCII FSR-primary string points to the payload of a
compact UTF-8 string object, its UTF-8 copy, which only the string refers to.
`_PyUnicode_AsSurrogatepassUTF8()` creates it on first use, under the critical
section of the string; `hash()`, `PyUnicode_AsUTF8()`,
`PyUnicode_AsUTF8AndSize()` and `re` share it. It is surrogatepass data like the
primary storage: the strict functions check the `has_surrogates` flag of the
copy. The flag of the string itself is not used, because its state must not
change after other threads can see it. A failed strict encoding also leaves the
copy behind, so code must not read the `utf8` slot directly. A character above
U+10FFFF, which only a faulty extension can write, raises `SystemError`.

The copy owns the position index, so conversions between indexes and byte
offsets cost the same as for a UTF-8 string. It is retained until the string is
destroyed, and `__sizeof__()` includes it. The first match of `re` therefore
encodes the whole subject even if it only looks at the first characters.

A write does not update the UTF-8 copy. A construction buffer must therefore not
be written after it was hashed, passed to `PyUnicode_AsUTF8()`, or used as the
subject, pattern or template of `re`: `PyUnicode_WriteChar()` and the other
write functions raise `SystemError`, and a raw `PyUnicode_WRITE()` leaves a stale
copy.

`PyCompactUnicodeObject` has the same size as before this change. One pointer
slot holds the representation that is not primary: the FSR and/or the position
index for UTF-8 storage (see above) and the `utf8` cache for FSR-primary
storage.

The layout and the non-limited direct-access API are incompatible with old
headers. Extensions using them need rebuilding and error handling updates.
Stable ABI function signatures are unchanged; their behavior must be validated
with limited-API extension tests. This implementation does not establish an
upstream transition schedule or an acceptance threshold for performance.

## Validation

The C API storage tests inspect lazy views without materializing them. They cover
ASCII/Latin-1/BMP/non-BMP values, embedded NUL, surrogatepass/surrogateescape,
virtual iteration, cache allocation failure and retry, and native operations.
Writer tests cover byte/character positions, read-only-to-owned UTF-8 transitions,
allocation-failure retry, formatting rollback, and direct integer output.
Existing string, codec, C API, formatting, serialization, and size tests cover
Python behavior and the legacy construction APIs. Run both debug GIL and debug
free-threaded configurations; cache publication requires concurrent testing.

For each out-of-tree build, run:

```sh
./python -m test -j2 test_str test_capi.test_unicode test_codecs test_sys test_hash
./python -m test -j2 test_faulthandler test_gdb.test_pretty_print
```

Additionally run `test_free_threading.test_str` in the `--disable-gil` build,
and `test_gdb.test_pretty_print -u cpu -m '*test_strings'` to include the longer
UTF-8 debugger regression. A full regression run is needed to cover consumers
outside the Unicode implementation. Stable ABI validation should also load the
same limited-API extension binary built against unchanged headers in both the
baseline and modified interpreters.

Measure UTF-8-only and FSR-materialized memory separately. UTF-8 increases the
payload size of Latin-1 and BMP-only non-ASCII strings; accessing their FSR adds a
second payload. ASCII-heavy strings containing a few wide code points may shrink.
The first indexed read away from both ends is linear, to build the position
index (3/8 byte per code point and 1/32 byte per byte); later indexed reads
use it.
