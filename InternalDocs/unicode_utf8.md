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

## Fixed-width access

`kind` records the required PEP 393 element width without allocating. `fsr` is
initially NULL, except for statically allocated Latin-1 singletons, which have a
static one-byte view. `_PyUnicode_GetFSR()` allocates a terminated array and
publishes it only after completion. The free-threaded build uses an acquire load
and a release store under the object's critical section. A failed allocation
leaves the object unchanged. A published view is retained until destruction.

`PyUnicode_DATA()` (macro and exported function), the typed data macros, and
`PyUnicode_READ_CHAR()` call `Py_FatalError()` if FSR allocation fails. These
legacy accessors do not require callers to handle a new allocation-failure
return value. `_PyUnicode_GetFSR()` remains fallible for internal consumers and
the explicit FSR view API. `PyUnicode_ReadChar()` retains its UTF-8 scan fallback
when FSR allocation fails. `PyUnicode_READ()` itself still operates on a
caller-supplied array.
Internal allocation-free consumers can scan with `_PyUnicode_ReadCharNoAlloc()`;
this is not the API for repeated random access.

Extensions can use three experimental, read-only APIs from `Python.h` (outside
the Limited API), without depending on the object's layout:

* `_PyUnicode_Export(str, formats, &view)` returns an already available format,
  with UTF-8 preferred over FSR whenever requested. It never materializes or
  converts a representation. A matching UTF-8 cache on an FSR-primary object
  counts as available; hashing such an object can therefore change the selected
  format. Unsupported requests raise `BufferError`.
* `_PyUnicode_GetFSRView(str, &view)` returns UCS1/UCS2/UCS4, materializing and
  caching FSR if necessary. Allocation failure leaves the object and output
  buffer unchanged. Existing FSR storage is reused.
* `_PyUnicodeUTF8View_Init(&view, str)` retains existing UTF-8 storage or owns a
  temporary surrogatepass encoding of an FSR-only string. It never fills the
  string's UTF-8 cache. Clear releases the owner and invalidates the pointer.

The first two use `Py_buffer` and `PyBuffer_Release()`. The view retains the
string, is read-only, and counts bytes in `len`; divide by `itemsize` for the
FSR code point count. Release ends pointer access without requesting cache
eviction. CPython currently retains materialized FSR until object destruction,
but another implementation may release or unpin storage earlier. The UTF-8
view also retains its owner, so none of these views require the caller to keep
a separate string reference. `_PyUnicode_Next()` remains an allocation-free
sequential API whose caller does keep the string alive.

All three storage APIs preserve lone surrogates and surrogate pairs without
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
Operations given explicit character offsets (contiguous slices, and searches,
counts and prefix/suffix matching with `start` or `end`) materialize or reuse
the FSR, so repeated calls at increasing offsets do not rescan the UTF-8
payload to locate each boundary. Without offsets, a UTF-8 string is always
processed as UTF-8, whether or not a FSR has been cached; the fixed-width paths
of those operations only serve FSR-primary strings. Search needles are read
sequentially or converted into a temporary matching-width buffer, without
materializing their FSR.

UTF-8 search, explicit-separator split/partition, replacement and tab expansion use
a UTF-8 view: existing storage is retained, while FSR-only inputs
are encoded into temporary owned bytes with surrogatepass. Cleanup is shared,
and the temporary encoding never populates the public strict UTF-8 cache.
This removes character-width dispatch and widening from these algorithms.
Operations without an existing-FSR path pay for encoding FSR-primary inputs
on each call; they are compatibility paths, and can be slower than their former
fixed-width implementations.

Character predicates (`isalpha`, `isalnum`, `isspace`, `isdecimal`, `isdigit`,
`isnumeric`, `islower`, `isupper`, `istitle`, and `isprintable`) decode sequentially
without allocating or consulting an FSR cache. `isascii`, `isidentifier`,
length, iteration, comparisons, hashing and UTF-8 output already have native
paths. Case conversion uses one loop over the same sequential reader for both
representations and writes mapped code points into a temporary UTF-8 buffer.
Final sigma copies the reader to look backward and forward through the original
code points, preserving case-ignorable context. `repr` writes escapes and printable
characters to a UTF-8 writer. Comparison uses byte ordering for two primary UTF-8
strings and a common sequential reader otherwise. Strip shares its UTF-8 loop
across storage types. Join, padding and repeat allocate a compact UTF-8 result
and copy bytes directly; FSR metadata is scanned to account for overestimated
character widths and lone surrogates.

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

The JSON scanner collects character count, width and surrogate metadata while
finding each string's closing quote. `_PyUnicode_FromUTF8AndMetadata()` copies
these trusted bytes without validating or scanning them again; its caller must
provide the exact character count and canonical width bound. JSON escaping uses
bounded, unaligned-safe word scans to find special bytes and copies unchanged
runs in bulk. Successful decoding reuses the document's known character count
when reporting its end position, scanning the shorter suffix when appropriate.

The fixed-width Writer fields and `Prepare`, `PrepareKind`, and `InitWithBuffer`
APIs have been removed. Numeric formatting (including locale grouping),
translation, UTF-7/8/16/32, ASCII, escape, charmap, and CJK decoders now write
UTF-8. Wide-character and UCS-4 appends encode input arrays directly, and
substring appends copy UTF-8 byte ranges without constructing temporary strings.
Decoder error positions and consumed counts still refer to input bytes.
The separate `wchar_t` decoding API retains its required fixed-width output.

A sole exact primary string may be retained read-only to preserve result
identity. A sole FSR input may also be retained until the next write or finish,
but finishing encodes it into a UTF-8 primary result. Preparing a subsequent
write copies or encodes retained contents into owned storage; allocation failure
leaves those contents intact. Writer buffers never use a writable FSR.
Extensions using the removed private layout or preparation APIs must migrate
to byte writes.

`Tools/scripts/bench_unicode_methods.py` measures first-call CPU time and retained
input memory; `--warm` measures calls after indexing has materialized a FSR,
and `--fsr` measures writable FSR inputs (requires `_testcapi`).
Use matching build options. Avoid interpreting debug-build ratios as release
performance claims. The byte-oriented methods preserve existing ASCII
specializations where applicable. Impossible matches are rejected using length
and known character-width metadata before scanning either payload.

## Construction and compatibility

`PyUnicode_New()` returns a writable FSR (inline for ASCII, separately allocated
for non-ASCII). Completed constructors and Writer results convert to compact
UTF-8. `PyUnicode_FromKindAndData()` encodes its input directly into UTF-8;
`PyUnicode_FromWideChar()` uses the UTF-8 writer. A 16-bit `wchar_t` input
combines valid surrogate pairs, while UCS2 input preserves individual surrogates.
Copies and subclasses of FSR construction buffers also encode to UTF-8;
subclasses retain separately allocated UTF-8 data. Slices finalized from FSR
use the same eager conversion. Lazy UTF-8 construction is a separate experiment
and is not part of this branch.

The existing `PyUnicode_WriteChar`, `PyUnicode_Fill`, and
`PyUnicode_CopyCharacters` contracts also allow a private, unused decoded string
to be modified. Such a string is promoted to FSR-primary storage in place:
`utf8_storage` continues to describe its allocation, while `fsr_primary` selects
the active representation. The original inline payload is no longer read.
`inline_length` preserves its allocation size for `__sizeof__`; `utf8_length` is
then available for a newly generated UTF-8 cache. Resizing copies these compact
allocations into a construction buffer rather than resizing their old payload.

Exporting an inline UTF-8 pointer records it in `utf8`, preventing a subsequent
promotion from invalidating that pointer. Hashing, interning, sharing, and other
uses continue to prohibit modification. Raw `PyUnicode_WRITE()` cannot notify
the object of a write and must only target a `PyUnicode_New()` construction buffer.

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
Python behavior and writable construction APIs. Run both debug GIL and debug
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

The Linux debug regression suite completed in two batches: 270 modules passed
in the initial run, followed by 211 passing modules in the retry/remaining batch
(including four repeated modules). Platform and optional-resource skips remain.
The final free-threaded run passed 713 tests, and a separately built `_decimal`
extension passed 738 tests. The same limited-API smoke-test binary passed with
both the baseline and modified debug interpreters.

Allocation-failure sweeps passed for 21 string and codec operations with a
precompiled regular expression. Compiling that expression inside the sweep can
crash in `tuple_alloc()` while resetting a freelist tuple's hash cache. The same
crash and C stack were reproduced on the unchanged baseline revision recorded below;
this pre-existing allocator-failure issue is outside the storage change.

Measure UTF-8-only and FSR-materialized memory separately. UTF-8 increases the
payload size of Latin-1 and BMP-only non-ASCII strings; accessing their FSR adds a
second payload. ASCII-heavy strings containing a few wide code points may shrink.
The first indexed read is linear; later indexed reads use the retained FSR.

`Tools/scripts/bench_unicode_storage.py` reports these sizes and exploratory
timings. On a 64-bit AArch64 debug build, for 4096-code-point strings:

| Content | Baseline bytes | UTF-8 bytes | After FSR access |
| --- | ---: | ---: | ---: |
| ASCII | 4137 | 4137 | 4137 |
| Latin-1 (`é`) | 4153 | 8265 | 12362 |
| BMP (`日`) | 8250 | 12361 | 20555 |
| Non-BMP (`😀`) | 16444 | 16457 | 32845 |
| 4095 ASCII + one `😀` | 16444 | 4172 | 20560 |

The baseline was revision `6dad8b88cc39d8f9f41c22502a0b52304b326dd9`;
both builds used GCC 13.3 and `--with-pydebug`. First non-ASCII indexed reads
took about 22–29 microseconds with this change, versus 0.5–2.5 microseconds in
the baseline. UTF-8 decode, encode, and non-ASCII concatenation improved in this
small experiment; hashing and warm BMP/non-BMP indexing sometimes regressed.
These debug-build measurements were collected while other tests were running
and are not release-build performance claims.
