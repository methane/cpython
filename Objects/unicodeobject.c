/*

Unicode implementation based on original code by Fredrik Lundh,
modified by Marc-Andre Lemburg <mal@lemburg.com>.

Major speed upgrades to the method implementations at the Reykjavik
NeedForSpeed sprint, by Fredrik Lundh and Andrew Dalke.

Copyright (c) Corporation for National Research Initiatives.

--------------------------------------------------------------------
The original string type implementation is:

  Copyright (c) 1999 by Secret Labs AB
  Copyright (c) 1999 by Fredrik Lundh

By obtaining, using, and/or copying this software and/or its
associated documentation, you agree that you have read, understood,
and will comply with the following terms and conditions:

Permission to use, copy, modify, and distribute this software and its
associated documentation for any purpose and without fee is hereby
granted, provided that the above copyright notice appears in all
copies, and that both that copyright notice and this permission notice
appear in supporting documentation, and that the name of Secret Labs
AB or the author not be used in advertising or publicity pertaining to
distribution of the software without specific, written prior
permission.

SECRET LABS AB AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO
THIS SOFTWARE, INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND
FITNESS.  IN NO EVENT SHALL SECRET LABS AB OR THE AUTHOR BE LIABLE FOR
ANY SPECIAL, INDIRECT OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT
OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
--------------------------------------------------------------------

*/

#include "Python.h"
#include "pycore_abstract.h"      // _PyIndex_Check()
#include "pycore_bytes_methods.h" // _Py_bytes_lower()
#include "pycore_bitutils.h"      // _Py_bswap32()
#include "pycore_bytesobject.h"   // _PyBytes_RepeatBuffer()
#include "pycore_ceval.h"         // _PyEval_GetBuiltin()
#include "pycore_codecs.h"        // _PyCodec_Lookup()
#include "pycore_critical_section.h" // Py_*_CRITICAL_SECTION_SEQUENCE_FAST
#include "pycore_format.h"        // F_LJUST
#include "pycore_initconfig.h"    // _PyStatus_OK()
#include "pycore_interp.h"        // PyInterpreterState.fs_codec
#include "pycore_long.h"          // _PyLong_FormatWriter()
#include "pycore_object.h"        // _PyObject_GC_TRACK(), _Py_FatalRefcountError()
#include "pycore_pathconfig.h"    // _Py_DumpPathConfig()
#include "pycore_pyerrors.h"      // _PyUnicodeTranslateError_Create()
#include "pycore_pyhash.h"        // _Py_HashSecret_t
#include "pycore_pylifecycle.h"   // _Py_SetFileSystemEncoding()
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_ucnhash.h"       // _PyUnicode_Name_CAPI
#include "pycore_unicodectype.h"  // _PyUnicode_IsXidStart
#include "pycore_unicodeobject.h" // struct _Py_unicode_state
#include "pycore_unicodeobject_generated.h"  // _PyUnicode_InitStaticStrings()

#include "stringlib/eq.h"         // unicode_eq()
#include <stddef.h>               // ptrdiff_t

#ifdef MS_WINDOWS
#include <windows.h>
#endif

#ifdef _Py_HAVE_ICONV
#include <iconv.h>                 // iconv_open()
#endif

#ifdef HAVE_NON_UNICODE_WCHAR_T_REPRESENTATION
#  include "pycore_fileutils.h"   // _Py_LocaleUsesNonUnicodeWchar()
#endif

/* Uncomment to display statistics on interned strings at exit
   in _PyUnicode_ClearInterned(). */
/* #define INTERNED_STATS 1 */


/*[clinic input]
class str "PyObject *" "&PyUnicode_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=4884c934de622cf6]*/

/*[python input]
class Py_UCS4_converter(CConverter):
    type = 'Py_UCS4'
    converter = 'convert_uc'

    def c_default_init(self):
        import libclinic
        self.c_default = libclinic.c_unichar_repr(self.default)

[python start generated code]*/
/*[python end generated code: output=da39a3ee5e6b4b0d input=22f057b68fd9a65a]*/

/* --- Globals ------------------------------------------------------------

NOTE: In the interpreter's initialization phase, some globals are currently
      initialized dynamically as needed. In the process Unicode objects may
      be created before the Unicode type is ready.

*/

#define MAX_UNICODE _Py_MAX_UNICODE
#define ensure_unicode _PyUnicode_EnsureUnicode

#ifdef Py_DEBUG
#  define _PyUnicode_CHECK(op) _PyUnicode_CheckConsistency(op, 0)
#else
#  define _PyUnicode_CHECK(op) PyUnicode_Check(op)
#endif

/* Primary UTF-8 payload of a non-ASCII UTF-8 storage object. */
static inline char *
unicode_utf8_data(PyObject *op)
{
    if (PyUnicode_IS_COMPACT(op)) {
        return (char *)(_PyCompactUnicodeObject_CAST(op) + 1);
    }
    return (char *)_PyUnicodeObject_CAST(op)->data.any;
}

/* Return the object which holds the UTF-8 data of a non-ASCII string: the
   string itself or, if it is FSR-primary, its UTF-8 copy, which must exist.
   The cached `utf8` pointer of a FSR-primary string points to the data of
   this copy. */
static inline PyObject *
unicode_utf8_object(PyObject *op)
{
    assert(!PyUnicode_IS_ASCII(op));
    if (_PyASCIIObject_CAST(op)->state.utf8_storage) {
        return op;
    }
    assert(_PyUnicode_UTF8(op) != NULL);
    return (PyObject *)((PyCompactUnicodeObject *)_PyUnicode_UTF8(op) - 1);
}

/* Return the string to search for a substring of `op`: `op` itself or the
   UTF-8 copy of a FSR-primary string, which is created on first use.  Unlike
   a temporary encoding, it is not made again by the next search, and it has
   a position index.  The result is borrowed from `op`. */
static PyObject *
unicode_utf8_holder(PyObject *op)
{
    if (PyUnicode_IS_ASCII(op) ||
        _PyASCIIObject_CAST(op)->state.utf8_storage) {
        return op;
    }
    if (_PyUnicode_AsSurrogatepassUTF8(op, NULL) == NULL) {
        return NULL;
    }
    return unicode_utf8_object(op);
}

static inline char* PyUnicode_UTF8(PyObject *op)
{
    assert(_PyUnicode_CHECK(op));
    if (PyUnicode_IS_COMPACT_ASCII(op)) {
        return ((char*)(_PyASCIIObject_CAST(op) + 1));
    }
    else {
        if (_PyASCIIObject_CAST(op)->state.utf8_storage) {
            if (_PyASCIIObject_CAST(op)->state.has_surrogates) {
                return NULL;
            }
            return unicode_utf8_data(op);
        }
        char *utf8 = _PyUnicode_UTF8(op);
        if (utf8 == NULL || PyUnicode_IS_ASCII(op)) {
            return utf8;
        }
        PyObject *copy = unicode_utf8_object(op);
        return _PyASCIIObject_CAST(copy)->state.has_surrogates ? NULL : utf8;
    }
}

static inline void PyUnicode_SET_UTF8(PyObject *op, char *utf8)
{
    FT_ATOMIC_STORE_PTR_RELEASE(_PyCompactUnicodeObject_CAST(op)->utf8, utf8);
}

static inline Py_ssize_t PyUnicode_UTF8_LENGTH(PyObject *op)
{
    assert(_PyUnicode_CHECK(op));
    if (PyUnicode_IS_COMPACT_ASCII(op)) {
         return _PyASCIIObject_CAST(op)->length;
    }
    else {
         return _PyCompactUnicodeObject_CAST(op)->utf8_length;
    }
}

static inline void PyUnicode_SET_UTF8_LENGTH(PyObject *op, Py_ssize_t length)
{
    _PyCompactUnicodeObject_CAST(op)->utf8_length = length;
}

#define _PyUnicode_LENGTH(op)                           \
    (_PyASCIIObject_CAST(op)->length)
#define _PyUnicode_STATE(op)                            \
    (_PyASCIIObject_CAST(op)->state)
#define _PyUnicode_HASH(op)                             \
    (_PyASCIIObject_CAST(op)->hash)

#define PyUnicode_HASH PyUnstable_Unicode_GET_CACHED_HASH

static inline void PyUnicode_SET_HASH(PyObject *op, Py_hash_t hash)
{
    FT_ATOMIC_STORE_SSIZE_RELAXED(_PyASCIIObject_CAST(op)->hash, hash);
}

#define _PyUnicode_DATA_ANY(op)                         \
    (_PyUnicodeObject_CAST(op)->data.any)

static inline int _PyUnicode_SHARE_UTF8(PyObject *op)
{
    assert(_PyUnicode_CHECK(op));
    assert(!PyUnicode_IS_COMPACT_ASCII(op));
    return (_PyUnicode_UTF8(op) == PyUnicode_DATA(op));
}


#define LATIN1 _Py_LATIN1_CHR

/* Forward declaration */
static PyObject *
unicode_encode_utf8(PyObject *unicode, _Py_error_handler error_handler,
                    const char *errors);
static PyObject *
unicode_decode_utf8(const char *s, Py_ssize_t size,
                    _Py_error_handler error_handler, const char *errors,
                    Py_ssize_t *consumed);
static Py_ssize_t
find_first_nonascii(const unsigned char *start, const unsigned char *end);
#ifdef Py_DEBUG
static inline int unicode_is_finalizing(void);
static int unicode_is_singleton(PyObject *unicode);
#endif


#define unicode_utf8_next _PyUnicode_ReadUTF8Char

/* Borrow the primary byte representation, including surrogatepass bytes.
   A NULL result means FSR-primary storage, not an error. */
const char *
_PyUnicode_GetPrimaryUTF8(PyObject *op, Py_ssize_t *size)
{
    if (PyUnicode_IS_ASCII(op)) {
        if (size != NULL) {
            *size = PyUnicode_GET_LENGTH(op);
        }
        return PyUnicode_DATA(op);
    }
    if (_PyASCIIObject_CAST(op)->state.utf8_storage) {
        PyCompactUnicodeObject *u = _PyCompactUnicodeObject_CAST(op);
        if (size != NULL) {
            *size = u->utf8_length;
        }
        return unicode_utf8_data(op);
    }
    return NULL;
}

/* Return already available surrogatepass UTF-8, without encoding or caching. */
static const char *
unicode_existing_utf8(PyObject *str, Py_ssize_t *size)
{
    const char *data = _PyUnicode_GetPrimaryUTF8(str, size);
    if (data == NULL) {
        data = _PyUnicode_UTF8(str);
        if (data != NULL && size != NULL) {
            *size = PyUnicode_UTF8_LENGTH(str);
        }
    }
    return data;
}

int
_PyUnicodeUTF8View_Init(_PyUnicodeUTF8View *view, PyObject *str)
{
    view->owner = NULL;
    view->size = 0;
    view->data = NULL;
    if (ensure_unicode(str) < 0) {
        return -1;
    }
    view->data = unicode_existing_utf8(str, &view->size);
    if (view->data == NULL) {
        view->owner = unicode_encode_utf8(str, _Py_ERROR_SURROGATEPASS, NULL);
        if (view->owner == NULL) {
            return -1;
        }
        view->data = PyBytes_AS_STRING(view->owner);
        view->size = PyBytes_GET_SIZE(view->owner);
    }
    else {
        view->owner = Py_NewRef(str);
    }
    return 0;
}

void
_PyUnicodeUTF8View_Clear(_PyUnicodeUTF8View *view)
{
    Py_CLEAR(view->owner);
    view->data = NULL;
    view->size = 0;
}

static void
unicode_utf8_views_clear(_PyUnicodeUTF8View *views, int count)
{
    for (int i = 0; i < count; i++) {
        _PyUnicodeUTF8View_Clear(&views[i]);
    }
}

/* The callers in this file keep `str` alive: existing UTF-8 is borrowed, and
   the view only owns the temporary encoding of an FSR-primary string. */
static inline int
unicode_utf8_view(_PyUnicodeUTF8View *view, PyObject *str)
{
    view->owner = NULL;
    view->data = unicode_existing_utf8(str, &view->size);
    return view->data != NULL ? 0 : _PyUnicodeUTF8View_Init(view, str);
}

static int
unicode_utf8_pair_init(_PyUnicodeUTF8View views[2], PyObject *a, PyObject *b)
{
    if (unicode_utf8_view(&views[0], a) < 0) {
        return -1;
    }
    if (unicode_utf8_view(&views[1], b) < 0) {
        _PyUnicodeUTF8View_Clear(&views[0]);
        return -1;
    }
    return 0;
}


/* --- Position index of UTF-8 strings ------------------------------------

   Python-level operations address a string by code point, while a UTF-8
   string is stored by byte.  The two are converted with an index that is
   built on first use, like the one of PyPy: for every 64 code points it
   records the byte offset of the first one, and the one-byte distances
   from there to every fourth code point.  It costs 24 bytes per 64 code
   points.  Converting an index to a byte offset is a table lookup plus at
   most three steps.  For the reverse, a second table gives the entry of
   every 256th byte (8 bytes per 256 bytes); the entry of any other byte is
   that one or one of the next four.

   The index is not built for positions within UNICODE_INDEX_NEAR code points
   of either end: they are found by scanning, so short strings and accesses
   such as s[0] or s[-1] never build an index.

   The object has one pointer slot for a secondary representation.  It
   holds NULL, the FSR cache, or a unicode_posindex with the low bit set.  The
   index then owns the FSR cache pointer.  The slot only changes in this
   order:

       NULL -> FSR -> index      NULL -> index

   Both caches are published with a compare-and-exchange: a thread that loses
   a race frees its own work.  There is no lock, because PyUnicode_READ_CHAR()
   and PyUnicode_DATA() must not detach the thread state or suspend a critical
   section of the caller.

   Statically allocated strings never get an index (they are single
   characters), and the low bit of their slot is not a tag. */

#define UNICODE_INDEX_NEAR 64

typedef struct {
    Py_ssize_t base;            /* byte offset of code point 64*k */
    unsigned char ofs[16];      /* byte offsets of 64*k + 4*j, from base */
} unicode_index_entry;

typedef struct {
    void *fsr;                  /* FSR cache, or NULL */
    Py_ssize_t *inverse;        /* the entry that contains byte 256*k */
    unicode_index_entry entries[1];     /* one more than needed: base is
                                           the size of the string */
} unicode_posindex;

static inline unicode_posindex *
unicode_slot_index(PyObject *op, uintptr_t slot)
{
    if ((slot & 1) && !_PyASCIIObject_CAST(op)->state.statically_allocated) {
        return (unicode_posindex *)(slot & ~(uintptr_t)1);
    }
    return NULL;
}

static inline uintptr_t
unicode_slot_load(PyObject *op)
{
    return (uintptr_t)FT_ATOMIC_LOAD_PTR_ACQUIRE(
        _PyCompactUnicodeObject_CAST(op)->fsr);
}

/* Return the FSR cache of a UTF-8 string, or NULL.  Never allocates. */
static inline void *
unicode_cached_fsr(PyObject *op)
{
    assert(_PyASCIIObject_CAST(op)->state.utf8_storage);
    uintptr_t slot = unicode_slot_load(op);
    unicode_posindex *index = unicode_slot_index(op, slot);
    if (index != NULL) {
        return FT_ATOMIC_LOAD_PTR_ACQUIRE(index->fsr);
    }
    return (void *)slot;
}

static inline unicode_posindex *
unicode_cached_index(PyObject *op)
{
    return unicode_slot_index(op, unicode_slot_load(op));
}

/* Return the size in bytes of the index of a UTF-8 string. */
static Py_ssize_t
unicode_index_size(PyObject *op)
{
    if (unicode_cached_index(op) == NULL) {
        return 0;
    }
    Py_ssize_t entries = ((PyUnicode_GET_LENGTH(op) + 63) >> 6) + 1;
    Py_ssize_t blocks = (PyUnicode_UTF8_LENGTH(op) + 255) >> 8;
    return offsetof(unicode_posindex, entries)
           + entries * sizeof(unicode_index_entry)
           + blocks * sizeof(Py_ssize_t);
}

/* Free the FSR cache and the index.  The caller owns the only reference. */
static void
unicode_clear_caches(PyObject *op)
{
    PyCompactUnicodeObject *u = _PyCompactUnicodeObject_CAST(op);
    unicode_posindex *index = unicode_cached_index(op);
    if (index != NULL) {
        PyMem_Free(index->fsr);
        PyMem_Free(index);
    }
    else {
        PyMem_Free(u->fsr);
    }
    u->fsr = NULL;
}

int
_PyUnicode_CacheState(PyObject *op)
{
    if (!_PyASCIIObject_CAST(op)->state.utf8_storage) {
        return 0;
    }
    return (unicode_cached_fsr(op) != NULL)
           | ((unicode_cached_index(op) != NULL) << 1);
}

static inline int
unicode_utf8_width(unsigned char lead)
{
    return lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
}

/* Bit 0 of every byte of the result is set if that byte of `word` starts
   a code point. */
static inline uint64_t
unicode_utf8_leads(uint64_t word)
{
    return ((~word >> 7) | (word >> 6)) & 0x0101010101010101ULL;
}

/* The number of code points that start in the eight bytes at `p`. */
static inline Py_ssize_t
unicode_utf8_count8(const unsigned char *p)
{
    uint64_t word;
    memcpy(&word, p, 8);
    return (Py_ssize_t)(
        (unicode_utf8_leads(word) * 0x0101010101010101ULL) >> 56);
}

static inline Py_ssize_t
unicode_utf8_count(const unsigned char *p, const unsigned char *end)
{
    Py_ssize_t count = 0;
    for (; end - p >= 8; p += 8) {
        count += unicode_utf8_count8(p);
    }
    for (; p < end; p++) {
        count += (*p & 0xc0) != 0x80;
    }
    return count;
}

/* Return the byte offset of code point `index` in the `size` bytes at
   `start`, which hold `length` code points, by scanning from the nearer
   end, eight bytes at a time. */
static Py_ssize_t
unicode_utf8_scan(const unsigned char *start, Py_ssize_t size,
                  Py_ssize_t length, Py_ssize_t index)
{
    const unsigned char *p = start, *end = start + size;
    if (index <= length / 2) {
        while (end - p >= 8) {
            Py_ssize_t count = unicode_utf8_count8(p);
            if (count > index) {
                break;
            }
            index -= count;
            p += 8;
        }
        while (p < end && ((*p & 0xc0) == 0x80 || index-- > 0)) {
            p++;
        }
        return p - start;
    }
    index = length - index;
    while (end - start >= 8) {
        Py_ssize_t count = unicode_utf8_count8(end - 8);
        if (count >= index) {
            break;
        }
        index -= count;
        end -= 8;
    }
    for (; index > 0; index--) {
        do { end--; } while ((*end & 0xc0) == 0x80);
    }
    return end - start;
}

/* Count the code points that start in the `n` bytes before `end`, without
   a loop.  n < 16, and the 16 bytes before `end` can be read. */
static inline Py_ssize_t
unicode_utf8_count_before(const unsigned char *end, Py_ssize_t n)
{
#if PY_LITTLE_ENDIAN
    uint64_t low, high;
    memcpy(&low, end - 16, 8);
    memcpy(&high, end - 8, 8);
    /* Keep the last n bytes: two shifts, because n can be 0. */
    int high_bits = 4 * (8 - (int)Py_MIN(n, 8));
    int low_bits = 4 * (8 - (int)Py_MAX(n - 8, 0));
    high = (unicode_utf8_leads(high) >> high_bits) >> high_bits;
    low = (unicode_utf8_leads(low) >> low_bits) >> low_bits;
    return (Py_ssize_t)(((low + high) * 0x0101010101010101ULL) >> 56);
#else
    return unicode_utf8_count(end - n, end);
#endif
}

static unicode_posindex *
unicode_index_build(PyObject *op)
{
    PyCompactUnicodeObject *u = _PyCompactUnicodeObject_CAST(op);
    Py_ssize_t length = PyUnicode_GET_LENGTH(op);
    Py_ssize_t count = (length + 63) >> 6;
    if ((size_t)count > (PY_SSIZE_T_MAX - sizeof(unicode_posindex))
                        / sizeof(unicode_index_entry)) {
        return NULL;
    }
    Py_ssize_t size = u->utf8_length;
    unicode_posindex *index = PyMem_Malloc(
        offsetof(unicode_posindex, entries)
        + (count + 1) * sizeof(unicode_index_entry)
        + ((size + 255) >> 8) * sizeof(Py_ssize_t));
    if (index == NULL) {
        return NULL;
    }
    index->fsr = NULL;
    index->inverse = (Py_ssize_t *)&index->entries[count + 1];
    const unsigned char *start = (const unsigned char *)unicode_utf8_data(op);
    unicode_index_entry *entry = NULL;
    /* Record the byte offset of every fourth code point.  `n` is the number
       of code points before byte `i`.  The unused offsets of the last entry
       are larger than any offset. */
#define RECORD(N, OFFSET)                                                   \
    do {                                                                    \
        if (((N) & 63) == 0) {                                              \
            entry = &index->entries[(N) >> 6];                              \
            entry->base = (OFFSET);                                         \
            memset(entry->ofs, 0xff, sizeof(entry->ofs));                   \
        }                                                                   \
        entry->ofs[((N) >> 2) & 15] =                                       \
            (unsigned char)((OFFSET) - entry->base);                        \
    } while (0)
    Py_ssize_t n = 0, i = 0;
#if PY_LITTLE_ENDIAN
    /* Eight bytes at a time: count the bytes that start a code point, and
       locate one of them only when a multiple of four is crossed. */
    const uint64_t ones = 0x0101010101010101ULL;
    for (; i + 8 <= size; i += 8) {
        uint64_t word;
        memcpy(&word, start + i, 8);
        uint64_t lead = ((~word >> 7) | (word >> 6)) & ones;
        Py_ssize_t count = (Py_ssize_t)((lead * ones) >> 56);
        Py_ssize_t skip = (4 - (n & 3)) & 3;
        while (skip < count) {
            uint64_t rest = lead;
            for (Py_ssize_t k = 0; k < skip; k++) {
                rest &= rest - 1;
            }
            uint64_t below = ((rest & (~rest + 1)) - 1) & ones;
            Py_ssize_t offset = i + (Py_ssize_t)((below * ones) >> 56);
            RECORD(n + skip, offset);
            skip += 4;
        }
        n += count;
    }
#endif
    for (; i < size; i++) {
        if ((start[i] & 0xc0) != 0x80) {
            if ((n & 3) == 0) {
                RECORD(n, i);
            }
            n++;
        }
    }
#undef RECORD
    assert(n == length);
    (void)length;
    index->entries[count].base = size;
    for (Py_ssize_t k = 0, j = 0; k < count; k++) {
        for (; (j << 8) < index->entries[k + 1].base; j++) {
            index->inverse[j] = k;
        }
    }
    return index;
}

/* Return the index, building it if needed.  Return NULL without setting an
   exception if it cannot be built; callers then scan. */
static unicode_posindex *
unicode_get_index(PyObject *op)
{
    unicode_posindex *index = unicode_cached_index(op);
    if (index != NULL ||
        _PyASCIIObject_CAST(op)->state.statically_allocated) {
        return index;
    }
    index = unicode_index_build(op);
    if (index == NULL) {
        return NULL;
    }
    void *slot = (void *)unicode_slot_load(op);
    do {
        unicode_posindex *other = unicode_slot_index(op, (uintptr_t)slot);
        if (other != NULL) {
            PyMem_Free(index);
            return other;
        }
        index->fsr = slot;
    } while (!_Py_atomic_compare_exchange_ptr(
                &_PyCompactUnicodeObject_CAST(op)->fsr, &slot,
                (void *)((uintptr_t)index | 1)));
    return index;
}

/* Return the byte offset of code point `index` of a UTF-8 string. */
static Py_ssize_t
unicode_utf8_offset(PyObject *op, Py_ssize_t index)
{
    assert(_PyASCIIObject_CAST(op)->state.utf8_storage);
    Py_ssize_t length = PyUnicode_GET_LENGTH(op);
    Py_ssize_t size = _PyCompactUnicodeObject_CAST(op)->utf8_length;
    assert(0 <= index && index <= length);
    if (index == 0) {
        return 0;
    }
    if (index == length) {
        return size;
    }
    if (size == length) {
        return index;
    }
    const unsigned char *start = (const unsigned char *)unicode_utf8_data(op);
    unicode_posindex *table = unicode_cached_index(op);
    if (table == NULL && index > UNICODE_INDEX_NEAR &&
        length - index > UNICODE_INDEX_NEAR) {
        table = unicode_get_index(op);
    }
    if (table == NULL) {
        return unicode_utf8_scan(start, size, length, index);
    }
    const unicode_index_entry *entry = &table->entries[index >> 6];
    const unsigned char *p = start + entry->base + entry->ofs[(index >> 2) & 15];
    for (Py_ssize_t i = index & 3; i > 0; i--) {
        p += unicode_utf8_width(*p);
    }
    return p - start;
}

/* Return the index of the code point that starts at byte `bytepos`. */
static Py_ssize_t
unicode_utf8_charpos(PyObject *op, Py_ssize_t bytepos)
{
    assert(_PyASCIIObject_CAST(op)->state.utf8_storage);
    Py_ssize_t length = PyUnicode_GET_LENGTH(op);
    Py_ssize_t size = _PyCompactUnicodeObject_CAST(op)->utf8_length;
    assert(0 <= bytepos && bytepos <= size);
    if (bytepos == 0) {
        return 0;
    }
    if (bytepos == size) {
        return length;
    }
    if (size == length) {
        return bytepos;
    }
    const unsigned char *start = (const unsigned char *)unicode_utf8_data(op);
    unicode_posindex *table = unicode_cached_index(op);
    if (table == NULL || bytepos < 16) {
        if (bytepos <= 4 * UNICODE_INDEX_NEAR) {
            return unicode_utf8_count(start, start + bytepos);
        }
        if (size - bytepos <= 4 * UNICODE_INDEX_NEAR) {
            return length - unicode_utf8_count(start + bytepos, start + size);
        }
        table = unicode_get_index(op);
        if (table == NULL) {
            return unicode_utf8_count(start, start + bytepos);
        }
    }
    /* An entry has at least 64 bytes: at most four steps. */
    Py_ssize_t k = table->inverse[bytepos >> 8];
    const unicode_index_entry *entry = &table->entries[k];
    for (; entry[1].base <= bytepos; entry++) {
        k++;
    }
    /* The last of the 16 offsets that is not after bytepos. */
    Py_ssize_t relative = bytepos - entry->base;
    Py_ssize_t j = (entry->ofs[8] <= relative) << 3;
    j += (entry->ofs[j + 4] <= relative) << 2;
    j += (entry->ofs[j + 2] <= relative) << 1;
    j += entry->ofs[j + 1] <= relative;
    return (k << 6) + (j << 2)
        + unicode_utf8_count_before(start + bytepos, relative - entry->ofs[j]);
}

/* The cursor is a byte offset for UTF-8 and a character offset for FSR. */
static Py_UCS4
unicode_next_codepoint(PyObject *op, Py_ssize_t *offset)
{
    if (_PyASCIIObject_CAST(op)->state.utf8_storage) {
        const unsigned char *start = (const unsigned char *)unicode_utf8_data(op);
        const unsigned char *p = start + *offset;
        Py_UCS4 ch = unicode_utf8_next(&p);
        *offset = p - start;
        return ch;
    }
    return PyUnicode_READ(PyUnicode_KIND(op), PyUnicode_DATA(op), (*offset)++);
}

int
_PyUnicode_Next(PyObject *str, Py_ssize_t *position, Py_UCS4 *ch)
{
    assert(PyUnicode_Check(str));
    assert(*position >= 0);
    Py_ssize_t end = PyUnicode_GET_LENGTH(str);
    if (_PyASCIIObject_CAST(str)->state.utf8_storage) {
        end = _PyCompactUnicodeObject_CAST(str)->utf8_length;
    }
    assert(*position <= end);
    if (*position == end) {
        return 0;
    }
    *ch = unicode_next_codepoint(str, position);
    return 1;
}

Py_UCS4
_PyUnicode_ReadCharIndexed(PyObject *op, Py_ssize_t index)
{
    assert(_PyASCIIObject_CAST(op)->state.utf8_storage);
    /* Like the FSR, the UTF-8 data ends with a null character. */
    assert(index >= 0 && index <= PyUnicode_GET_LENGTH(op));
    const void *fsr = unicode_cached_fsr(op);
    if (fsr != NULL) {
        return PyUnicode_READ(PyUnicode_KIND(op), fsr, index);
    }
    const unsigned char *p = (const unsigned char *)unicode_utf8_data(op)
        + unicode_utf8_offset(op, index);
    return *p < 0x80 ? *p : unicode_utf8_next(&p);
}

int
_PyUnicode_EqualUTF8(PyObject *left, PyObject *right)
{
    Py_ssize_t length = PyUnicode_GET_LENGTH(left);
    if (length != PyUnicode_GET_LENGTH(right)) {
        return 0;
    }
    Py_ssize_t size1, size2;
    const char *data1 = _PyUnicode_GetPrimaryUTF8(left, &size1);
    const char *data2 = _PyUnicode_GetPrimaryUTF8(right, &size2);
    if (data1 != NULL && data2 != NULL) {
        return size1 == size2 && memcmp(data1, data2, size1) == 0;
    }
    Py_ssize_t a = 0, b = 0;
    for (Py_ssize_t i = 0; i < length; i++) {
        if (unicode_next_codepoint(left, &a) != unicode_next_codepoint(right, &b)) {
            return 0;
        }
    }
    return 1;
}

/* Return the FSR cache of a UTF-8 string, creating it if necessary.  The
   legacy direct-access APIs have no allocation-failure return convention. */
void *
_PyUnicode_GetFSROrFatal(PyObject *op)
{
    assert(_PyASCIIObject_CAST(op)->state.utf8_storage);
    void *data = unicode_cached_fsr(op);
    if (data != NULL) {
        return data;
    }
    Py_ssize_t length = PyUnicode_GET_LENGTH(op);
    int kind = PyUnicode_KIND(op);
    data = length <= PY_SSIZE_T_MAX / kind - 1
        ? PyMem_Malloc((length + 1) * kind) : NULL;
    if (data == NULL) {
        Py_FatalError("cannot allocate Unicode fixed-width representation");
    }
    const unsigned char *p = (const unsigned char *)unicode_utf8_data(op);
    for (Py_ssize_t i = 0; i < length; i++) {
        PyUnicode_WRITE(kind, data, i, unicode_utf8_next(&p));
    }
    PyUnicode_WRITE(kind, data, length, 0);
    void *other = NULL;
    if (_Py_atomic_compare_exchange_ptr(
            &_PyCompactUnicodeObject_CAST(op)->fsr, &other, data)) {
        return data;
    }
    unicode_posindex *index = unicode_slot_index(op, (uintptr_t)other);
    if (index != NULL) {
        other = NULL;
        if (_Py_atomic_compare_exchange_ptr(&index->fsr, &other, data)) {
            return data;
        }
    }
    PyMem_Free(data);
    return other;
}

static int32_t
unicode_export_buffer(PyObject *str, const void *data, Py_ssize_t size,
                      int32_t format, Py_buffer *view)
{
    if (PyBuffer_FillInfo(view, str, (void *)data, size, 1, PyBUF_SIMPLE) < 0) {
        return -1;
    }
    switch (format) {
    case _PyUnicode_FORMAT_UCS2:
        view->format = "=H";
        view->itemsize = 2;
        break;
    case _PyUnicode_FORMAT_UCS4:
        view->format = "=I";
        view->itemsize = 4;
        break;
    default:
        view->format = "B";
        break;
    }
    return format;
}

int32_t
_PyUnicode_Export(PyObject *str, int32_t requested_formats, Py_buffer *view)
{
    if (str == NULL || view == NULL) {
        PyErr_BadInternalCall();
        return -1;
    }
    if (ensure_unicode(str) < 0) {
        return -1;
    }
    int32_t format = -1;
    Py_BEGIN_CRITICAL_SECTION(str);
    Py_ssize_t size;
    const void *data = NULL;
    if (requested_formats & _PyUnicode_FORMAT_UTF8) {
        data = unicode_existing_utf8(str, &size);
    }
    if (data != NULL) {
        format = unicode_export_buffer(str, data, size,
                                       _PyUnicode_FORMAT_UTF8, view);
    }
    else {
        int kind = PyUnicode_KIND(str);
        /* The UCS format bits coincide with the PEP 393 character widths. */
        if (requested_formats & kind) {
            if (_PyASCIIObject_CAST(str)->state.utf8_storage) {
                data = unicode_cached_fsr(str);
            }
            else {
                data = PyUnicode_DATA(str);
            }
        }
        if (data != NULL) {
            format = unicode_export_buffer(str, data,
                PyUnicode_GET_LENGTH(str) * kind, kind, view);
        }
        else {
            PyErr_SetString(PyExc_BufferError,
                            "requested Unicode representation is not available");
        }
    }
    Py_END_CRITICAL_SECTION();
    return format;
}


// Return a reference to the immortal empty string singleton.
PyObject*
_PyUnicode_GetEmpty(void)
{
    _Py_DECLARE_STR(empty, "");
    return &_Py_STR(empty);
}

/* This dictionary holds per-interpreter interned strings.
 * See InternalDocs/string_interning.md for details.
 */
static inline PyObject *get_interned_dict(PyInterpreterState *interp)
{
    return _Py_INTERP_CACHED_OBJECT(interp, interned_strings);
}

/* This hashtable holds statically allocated interned strings.
 * See InternalDocs/string_interning.md for details.
 */
#define INTERNED_STRINGS _PyRuntime.cached_objects.interned_strings

/* Get number of all interned strings for the current interpreter. */
Py_ssize_t
_PyUnicode_InternedSize(void)
{
    PyObject *dict = get_interned_dict(_PyInterpreterState_GET());
    return _Py_hashtable_len(INTERNED_STRINGS) + PyDict_GET_SIZE(dict);
}

/* Get number of immortal interned strings for the current interpreter. */
Py_ssize_t
_PyUnicode_InternedSize_Immortal(void)
{
    PyObject *dict = get_interned_dict(_PyInterpreterState_GET());
    PyObject *key, *value;
    Py_ssize_t pos = 0;
    Py_ssize_t count = 0;

    // It's tempting to keep a count and avoid a loop here. But, this function
    // is intended for refleak tests. It spends extra work to report the true
    // value, to help detect bugs in optimizations.

    while (PyDict_Next(dict, &pos, &key, &value)) {
        assert(PyUnicode_CHECK_INTERNED(key) != SSTATE_INTERNED_IMMORTAL_STATIC);
        if (PyUnicode_CHECK_INTERNED(key) == SSTATE_INTERNED_IMMORTAL) {
           count++;
       }
    }
    return _Py_hashtable_len(INTERNED_STRINGS) + count;
}

static Py_hash_t unicode_hash(PyObject *);

static Py_uhash_t
hashtable_unicode_hash(const void *key)
{
    return unicode_hash((PyObject *)key);
}

static int
hashtable_unicode_compare(const void *key1, const void *key2)
{
    PyObject *obj1 = (PyObject *)key1;
    PyObject *obj2 = (PyObject *)key2;
    if (obj1 != NULL && obj2 != NULL) {
        return unicode_eq(obj1, obj2);
    }
    else {
        return obj1 == obj2;
    }
}

/* Return true if this interpreter should share the main interpreter's
   intern_dict.  That's important for interpreters which load basic
   single-phase init extension modules (m_size == -1).  There could be interned
   immortal strings that are shared between interpreters, due to the
   PyDict_Update(mdict, m_copy) call in import_find_extension().

   It's not safe to deallocate those strings until all interpreters that
   potentially use them are freed.  By storing them in the main interpreter, we
   ensure they get freed after all other interpreters are freed.
*/
static bool
has_shared_intern_dict(PyInterpreterState *interp)
{
    PyInterpreterState *main_interp = _PyInterpreterState_Main();
    return interp != main_interp  && interp->feature_flags & Py_RTFLAGS_USE_MAIN_OBMALLOC;
}

static int
init_interned_dict(PyInterpreterState *interp)
{
    assert(get_interned_dict(interp) == NULL);
    PyObject *interned;
    if (has_shared_intern_dict(interp)) {
        interned = get_interned_dict(_PyInterpreterState_Main());
        Py_INCREF(interned);
    }
    else {
        interned = PyDict_New();
        if (interned == NULL) {
            return -1;
        }
    }
    _Py_INTERP_CACHED_OBJECT(interp, interned_strings) = interned;
    return 0;
}

static void
clear_interned_dict(PyInterpreterState *interp)
{
    PyObject *interned = get_interned_dict(interp);
    if (interned != NULL) {
        if (!has_shared_intern_dict(interp)) {
            // only clear if the dict belongs to this interpreter
            PyDict_Clear(interned);
        }
        Py_DECREF(interned);
        _Py_INTERP_CACHED_OBJECT(interp, interned_strings) = NULL;
    }
}

static PyStatus
init_global_interned_strings(PyInterpreterState *interp)
{
    assert(INTERNED_STRINGS == NULL);
    _Py_hashtable_allocator_t hashtable_alloc = {PyMem_RawMalloc, PyMem_RawFree};

    INTERNED_STRINGS = _Py_hashtable_new_full(
        hashtable_unicode_hash,
        hashtable_unicode_compare,
        // Objects stored here are immortal and statically allocated,
        // so we don't need key_destroy_func & value_destroy_func:
        NULL,
        NULL,
        &hashtable_alloc
    );
    if (INTERNED_STRINGS == NULL) {
        PyErr_Clear();
        return _PyStatus_ERR("failed to create global interned dict");
    }

    /* Intern statically allocated string identifiers, deepfreeze strings,
        * and one-byte latin-1 strings.
        * This must be done before any module initialization so that statically
        * allocated string identifiers are used instead of heap allocated strings.
        * Deepfreeze uses the interned identifiers if present to save space
        * else generates them and they are interned to speed up dict lookups.
    */
    _PyUnicode_InitStaticStrings(interp);

    for (int i = 0; i < 256; i++) {
        PyObject *s = LATIN1(i);
        _PyUnicode_InternStatic(interp, &s);
        assert(s == LATIN1(i));
    }
#ifdef Py_DEBUG
    assert(_PyUnicode_CheckConsistency(&_Py_STR(empty), 1));

    for (int i = 0; i < 256; i++) {
        assert(_PyUnicode_CheckConsistency(LATIN1(i), 1));
    }
#endif
    return _PyStatus_OK();
}

static void clear_global_interned_strings(void)
{
    if (INTERNED_STRINGS != NULL) {
        _Py_hashtable_destroy(INTERNED_STRINGS);
        INTERNED_STRINGS = NULL;
    }
}

#define _Py_RETURN_UNICODE_EMPTY()   \
    do {                             \
        return _PyUnicode_GetEmpty();\
    } while (0)


/* Fast detection of the most frequent whitespace characters */
const unsigned char _Py_ascii_whitespace[] = {
    0, 0, 0, 0, 0, 0, 0, 0,
/*     case 0x0009: * CHARACTER TABULATION */
/*     case 0x000A: * LINE FEED */
/*     case 0x000B: * LINE TABULATION */
/*     case 0x000C: * FORM FEED */
/*     case 0x000D: * CARRIAGE RETURN */
    0, 1, 1, 1, 1, 1, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
/*     case 0x001C: * FILE SEPARATOR */
/*     case 0x001D: * GROUP SEPARATOR */
/*     case 0x001E: * RECORD SEPARATOR */
/*     case 0x001F: * UNIT SEPARATOR */
    0, 0, 0, 0, 1, 1, 1, 1,
/*     case 0x0020: * SPACE */
    1, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,

    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0
};

/* forward */
static PyObject* get_latin1_char(unsigned char ch);


static PyObject *
_PyUnicode_FromUCS1(const Py_UCS1 *s, Py_ssize_t size);
static PyObject *
_PyUnicode_FromUCS2(const Py_UCS2 *s, Py_ssize_t size);
static PyObject *
_PyUnicode_FromUCS4(const Py_UCS4 *s, Py_ssize_t size);
static PyObject *
_PyUnicode_FromUTF8AndMetadata(const char *data, Py_ssize_t size,
                              Py_ssize_t length, Py_UCS4 maxchar, int surrogates);
static int
_copy_characters(PyObject *to, Py_ssize_t to_start,
                 PyObject *from, Py_ssize_t from_start,
                 Py_ssize_t how_many);

static PyObject *
unicode_encode_call_errorhandler(const char *errors,
       PyObject **errorHandler,const char *encoding, const char *reason,
       PyObject *unicode, PyObject **exceptionObject,
       Py_ssize_t startpos, Py_ssize_t endpos, Py_ssize_t *newpos);

static void
raise_encode_exception(PyObject **exceptionObject,
                       const char *encoding,
                       PyObject *unicode,
                       Py_ssize_t startpos, Py_ssize_t endpos,
                       const char *reason);

/* Same for linebreaks */
static const unsigned char ascii_linebreak[] = {
    0, 0, 0, 0, 0, 0, 0, 0,
/*         0x000A, * LINE FEED */
/*         0x000B, * LINE TABULATION */
/*         0x000C, * FORM FEED */
/*         0x000D, * CARRIAGE RETURN */
    0, 0, 1, 1, 1, 1, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
/*         0x001C, * FILE SEPARATOR */
/*         0x001D, * GROUP SEPARATOR */
/*         0x001E, * RECORD SEPARATOR */
    0, 0, 0, 0, 1, 1, 1, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,

    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0
};

static int convert_uc(PyObject *obj, void *addr);

struct encoding_map;
#include "clinic/unicodeobject.c.h"

_Py_error_handler
_Py_GetErrorHandler(const char *errors)
{
    if (errors == NULL || strcmp(errors, "strict") == 0) {
        return _Py_ERROR_STRICT;
    }
    if (strcmp(errors, "surrogateescape") == 0) {
        return _Py_ERROR_SURROGATEESCAPE;
    }
    if (strcmp(errors, "replace") == 0) {
        return _Py_ERROR_REPLACE;
    }
    if (strcmp(errors, "ignore") == 0) {
        return _Py_ERROR_IGNORE;
    }
    if (strcmp(errors, "backslashreplace") == 0) {
        return _Py_ERROR_BACKSLASHREPLACE;
    }
    if (strcmp(errors, "surrogatepass") == 0) {
        return _Py_ERROR_SURROGATEPASS;
    }
    if (strcmp(errors, "xmlcharrefreplace") == 0) {
        return _Py_ERROR_XMLCHARREFREPLACE;
    }
    return _Py_ERROR_OTHER;
}


static _Py_error_handler
get_error_handler_wide(const wchar_t *errors)
{
    if (errors == NULL || wcscmp(errors, L"strict") == 0) {
        return _Py_ERROR_STRICT;
    }
    if (wcscmp(errors, L"surrogateescape") == 0) {
        return _Py_ERROR_SURROGATEESCAPE;
    }
    if (wcscmp(errors, L"replace") == 0) {
        return _Py_ERROR_REPLACE;
    }
    if (wcscmp(errors, L"ignore") == 0) {
        return _Py_ERROR_IGNORE;
    }
    if (wcscmp(errors, L"backslashreplace") == 0) {
        return _Py_ERROR_BACKSLASHREPLACE;
    }
    if (wcscmp(errors, L"surrogatepass") == 0) {
        return _Py_ERROR_SURROGATEPASS;
    }
    if (wcscmp(errors, L"xmlcharrefreplace") == 0) {
        return _Py_ERROR_XMLCHARREFREPLACE;
    }
    return _Py_ERROR_OTHER;
}


static inline int
unicode_check_encoding_errors(const char *encoding, const char *errors)
{
    if (encoding == NULL && errors == NULL) {
        return 0;
    }

    PyInterpreterState *interp = _PyInterpreterState_GET();
#ifndef Py_DEBUG
    /* In release mode, only check in development mode (-X dev) */
    if (!_PyInterpreterState_GetConfig(interp)->dev_mode) {
        return 0;
    }
#else
    /* Always check in debug mode */
#endif

    /* Avoid calling _PyCodec_Lookup() and PyCodec_LookupError() before the
       codec registry is ready: before_PyUnicode_InitEncodings() is called. */
    if (!interp->unicode.fs_codec.encoding) {
        return 0;
    }

    /* Disable checks during Python finalization. For example, it allows to
     * call PyObject_Dump() during finalization for debugging purpose.
     */
    if (_PyInterpreterState_GetFinalizing(interp) != NULL) {
        return 0;
    }

    if (encoding != NULL
        // Fast path for the most common built-in encodings. Even if the codec
        // is cached, _PyCodec_Lookup() decodes the bytes string from UTF-8 to
        // create a temporary Unicode string (the key in the cache).
        && strcmp(encoding, "utf-8") != 0
        && strcmp(encoding, "utf8") != 0
        && strcmp(encoding, "ascii") != 0)
    {
        PyObject *handler = _PyCodec_Lookup(encoding);
        if (handler == NULL) {
            return -1;
        }
        Py_DECREF(handler);
    }

    if (errors != NULL
        // Fast path for the most common built-in error handlers.
        && strcmp(errors, "strict") != 0
        && strcmp(errors, "ignore") != 0
        && strcmp(errors, "replace") != 0
        && strcmp(errors, "surrogateescape") != 0
        && strcmp(errors, "surrogatepass") != 0)
    {
        PyObject *handler = PyCodec_LookupError(errors);
        if (handler == NULL) {
            return -1;
        }
        Py_DECREF(handler);
    }
    return 0;
}


int
_PyUnicode_CheckConsistency(PyObject *op, int check_content)
{
#define CHECK(expr) \
    do { if (!(expr)) { _PyObject_ASSERT_FAILED_MSG(op, Py_STRINGIFY(expr)); } } while (0)
#ifdef Py_GIL_DISABLED
# define CHECK_IF_GIL(expr) (void)(expr)
# define CHECK_IF_FT(expr) CHECK(expr)
#else
# define CHECK_IF_GIL(expr) CHECK(expr)
# define CHECK_IF_FT(expr) (void)(expr)
#endif

    assert(op != NULL);
    CHECK(PyUnicode_Check(op));

    PyASCIIObject *ascii = _PyASCIIObject_CAST(op);
    int kind = ascii->state.kind;
    if (ascii->state.utf8_storage) {
        PyCompactUnicodeObject *u = (PyCompactUnicodeObject *)op;
        CHECK(!ascii->state.ascii);
        const unsigned char *start = (const unsigned char *)unicode_utf8_data(op);
        CHECK(start[u->utf8_length] == 0);
        if (check_content) {
            const unsigned char *p = (const unsigned char *)unicode_utf8_data(op);
            int surrogates = 0;
            for (Py_ssize_t i = 0; i < ascii->length; i++) {
                CHECK(p < start + u->utf8_length);
                Py_UCS4 ch = unicode_utf8_next(&p);
                CHECK(ch <= MAX_UNICODE);
                surrogates |= Py_UNICODE_IS_SURROGATE(ch);
            }
            CHECK(p == start + u->utf8_length);
            CHECK(surrogates == ascii->state.has_surrogates);
        }
        return 1;
    }

    if (ascii->state.ascii == 1 && ascii->state.compact == 1) {
        CHECK(kind == PyUnicode_1BYTE_KIND);
    }
    else {
        PyCompactUnicodeObject *compact = _PyCompactUnicodeObject_CAST(op);
        void *data;

        if (ascii->state.compact == 1) {
            data = compact + 1;
            CHECK(kind == PyUnicode_1BYTE_KIND
                                 || kind == PyUnicode_2BYTE_KIND
                                 || kind == PyUnicode_4BYTE_KIND);
            CHECK(ascii->state.ascii == 0);
            CHECK(_PyUnicode_UTF8(op) != data);
        }
        else {
            PyUnicodeObject *unicode = _PyUnicodeObject_CAST(op);

            data = unicode->data.any;
            CHECK(kind == PyUnicode_1BYTE_KIND
                     || kind == PyUnicode_2BYTE_KIND
                     || kind == PyUnicode_4BYTE_KIND);
            CHECK(ascii->state.compact == 0);
            CHECK(data != NULL);
            if (ascii->state.ascii) {
                CHECK(_PyUnicode_UTF8(op) == data);
                CHECK(compact->utf8_length == ascii->length);
            }
            else {
                CHECK(_PyUnicode_UTF8(op) != data);
            }
        }
#ifndef Py_GIL_DISABLED
        if (_PyUnicode_UTF8(op) == NULL)
            CHECK(compact->utf8_length == 0);
#endif
    }

    /* check that the best kind is used: O(n) operation */
    const void *data = PyUnicode_DATA(ascii);
    if (check_content) {
        Py_ssize_t i;
        Py_UCS4 maxchar = 0;
        Py_UCS4 ch;

        for (i=0; i < ascii->length; i++)
        {
            ch = PyUnicode_READ(kind, data, i);
            if (ch > maxchar)
                maxchar = ch;
        }
        if (kind == PyUnicode_1BYTE_KIND) {
            if (ascii->state.ascii == 0) {
                CHECK(maxchar >= 128);
                CHECK(maxchar <= 255);
            }
            else
                CHECK(maxchar < 128);
        }
        else if (kind == PyUnicode_2BYTE_KIND) {
            CHECK(maxchar >= 0x100);
            CHECK(maxchar <= 0xFFFF);
        }
        else {
            CHECK(maxchar >= 0x10000);
            CHECK(maxchar <= MAX_UNICODE);
        }
    }

    // Detect buffer overflow: check if the trailing null character
    // has been overridden
    CHECK(PyUnicode_READ(kind, data, ascii->length) == 0);

    /* Check interning state */
#ifdef Py_DEBUG
    // Note that we do not check `_Py_IsImmortal(op)` in the GIL-enabled build
    // since stable ABI extensions can make immortal strings mortal (but with a
    // high enough refcount).
    switch (PyUnicode_CHECK_INTERNED(op)) {
        case SSTATE_NOT_INTERNED:
            if (ascii->state.statically_allocated) {
                // This state is for two exceptions:
                // - strings are currently checked before they're interned
                // - the 256 one-latin1-character strings
                //   are static but use SSTATE_NOT_INTERNED
            }
            else {
                CHECK_IF_GIL(!_Py_IsImmortal(op));
            }
            break;
        case SSTATE_INTERNED_MORTAL:
            CHECK(!ascii->state.statically_allocated);
            CHECK_IF_GIL(!_Py_IsImmortal(op));
            break;
        case SSTATE_INTERNED_IMMORTAL:
            CHECK(!ascii->state.statically_allocated);
            CHECK_IF_FT(_Py_IsImmortal(op));
            break;
        case SSTATE_INTERNED_IMMORTAL_STATIC:
            CHECK(ascii->state.statically_allocated);
            CHECK_IF_FT(_Py_IsImmortal(op));
            break;
        default:
            Py_UNREACHABLE();
    }
#endif

    return 1;

#undef CHECK
}

PyObject*
_PyUnicode_Result(PyObject *unicode)
{
    assert(_PyUnicode_CHECK(unicode));

    Py_ssize_t length = PyUnicode_GET_LENGTH(unicode);
    if (length == 0) {
        PyObject *empty = _PyUnicode_GetEmpty();
        if (unicode != empty) {
            Py_DECREF(unicode);
        }
        return empty;
    }

    if (length == 1) {
        int kind = PyUnicode_KIND(unicode);
        if (kind == PyUnicode_1BYTE_KIND) {
            Py_UCS1 ch = PyUnicode_READ_CHAR(unicode, 0);
            PyObject *latin1_char = LATIN1(ch);
            if (unicode != latin1_char) {
                Py_DECREF(unicode);
            }
            return latin1_char;
        }
    }

    assert(_PyUnicode_CheckConsistency(unicode, 1));
    if (_PyUnicode_GetPrimaryUTF8(unicode, NULL) != NULL) {
        return unicode;
    }
    /* Consume the completed FSR-primary buffer. */
    PyObject *result = PyUnicode_FromKindAndData(PyUnicode_KIND(unicode),
                                                 PyUnicode_DATA(unicode), length);
    Py_DECREF(unicode);
    return result;
}
#define unicode_result _PyUnicode_Result

static PyObject*
unicode_result_unchanged(PyObject *unicode)
{
    if (PyUnicode_CheckExact(unicode)) {
        return Py_NewRef(unicode);
    }
    else
        /* Subtype -- return genuine unicode string with the same value. */
        return _PyUnicode_Copy(unicode);
}


/* These metadata checks do not require either representation's data. */
static inline int
unicode_cannot_contain(PyObject *self, PyObject *substring)
{
    if (PyUnicode_GET_LENGTH(self) < PyUnicode_GET_LENGTH(substring)) {
        return 1;
    }
    /* An FSR-primary string may have an overestimated maximum character. */
    if (_PyASCIIObject_CAST(substring)->state.utf8_storage) {
        return PyUnicode_KIND(self) < PyUnicode_KIND(substring) ||
            (PyUnicode_IS_ASCII(self) && !PyUnicode_IS_ASCII(substring));
    }
    return 0;
}


/* Locate a code point boundary in the primary UTF-8 data of `owner`, using
   the position index. */
static const unsigned char *
unicode_utf8_at(PyObject *owner, const char *data, Py_ssize_t size,
                Py_ssize_t length, Py_ssize_t index)
{
    assert(0 <= index && index <= length);
    assert(data == _PyUnicode_GetPrimaryUTF8(owner, NULL));
    const unsigned char *p = (const unsigned char *)data;
    if (size == length) {
        return p + index;
    }
    return p + unicode_utf8_offset(owner, index);
}

static Py_UCS4
unicode_utf8_prev(const unsigned char **ptr)
{
    const unsigned char *p = *ptr;
    do { p--; } while ((*p & 0xc0) == 0x80);
    *ptr = p;
    return unicode_utf8_next(&p);
}

/* Sequential readers scan the primary representation. A UTF-8 string's FSR
   cache is not used; unicode_scan_seek() moves the reader with the position
   index. */
typedef struct {
    int kind;
    const void *data;
    const unsigned char *utf8;
} unicode_scan;

static inline Py_ALWAYS_INLINE void
unicode_scan_init_inline(unicode_scan *reader, PyObject *self)
{
    reader->kind = PyUnicode_KIND(self);
    if (_PyASCIIObject_CAST(self)->state.utf8_storage) {
        reader->data = NULL;
        reader->utf8 = (const unsigned char *)unicode_utf8_data(self);
    }
    else {
        reader->data = PyUnicode_DATA(self);
        reader->utf8 = NULL;
    }
}

/* The callers of unicode_scan_init_inline() keep the reader in registers in
   their loops; the other callers share this code. */
static void
unicode_scan_init(unicode_scan *reader, PyObject *self)
{
    unicode_scan_init_inline(reader, self);
}

static inline Py_UCS4
unicode_scan_next(unicode_scan *reader, Py_ssize_t index)
{
    return reader->data != NULL
        ? PyUnicode_READ(reader->kind, reader->data, index)
        : unicode_utf8_next(&reader->utf8);
}

static inline Py_UCS4
unicode_scan_prev(unicode_scan *reader, Py_ssize_t index)
{
    return reader->data != NULL
        ? PyUnicode_READ(reader->kind, reader->data, index)
        : unicode_utf8_prev(&reader->utf8);
}

/* Move a sequential reader of a UTF-8-primary string to a character
   position, using the position index. */
static void
unicode_scan_seek(unicode_scan *reader, PyObject *self, Py_ssize_t position)
{
    if (reader->data == NULL) {
        reader->utf8 = (const unsigned char *)unicode_utf8_data(self)
            + unicode_utf8_offset(self, position);
    }
}


/* The largest byte of validated UTF-8 determines the FSR width without
   decoding every code point. */
static inline Py_UCS4
unicode_utf8_byte_maxchar(unsigned char maxbyte)
{
    return maxbyte < 0x80 ? 0x7fU : maxbyte < 0xc4 ? 0xffU :
           maxbyte < 0xf0 ? 0xffffU : MAX_UNICODE;
}

static Py_UCS4
unicode_utf8_maxchar_from_byte(const char *data, Py_ssize_t size,
                               unsigned char maxbyte, int *surrogates)
{
    const unsigned char *p = (const unsigned char *)data;
    unsigned char found = 0;
    if (maxbyte >= 0xed) {
        /* A surrogate starts with 0xed, and so do most Hangul syllables.
           Text whose largest bytes come from fullwidth forms or 4-byte
           characters often has no 0xed at all. */
        const unsigned char *first = memchr(p, 0xed, size);
        if (first != NULL) {
            for (Py_ssize_t i = first - p + 1; i < size; i++) {
                found |= (p[i - 1] == 0xed) & (p[i] >= 0xa0);
            }
        }
    }
    *surrogates = found;
    return unicode_utf8_byte_maxchar(maxbyte);
}

/* Create a string from a part of a validated UTF-8 payload: the code points
   are counted, the bytes are not validated again. */
static Py_NO_INLINE PyObject *
unicode_utf8_part(const char *data, Py_ssize_t size)
{
    const unsigned char *p = (const unsigned char *)data;
    const unsigned char *end = p + size;
    Py_ssize_t length = find_first_nonascii(p, end);
    if (length == size) {
        return _PyUnicode_FromASCII(data, size);
    }
    p += length;
    Py_UCS4 maxchar = 127;
    int surrogates = 0;
    if (size < 16) {
        /* Decoding is faster than a vectorized loop for a few characters. */
        for (; p < end; length++) {
            Py_UCS4 ch = unicode_utf8_next(&p);
            maxchar = Py_MAX(maxchar, ch);
            surrogates |= Py_UNICODE_IS_SURROGATE(ch);
        }
    }
    else {
        unsigned char maxbyte = 0;
        while (p < end) {
            /* A byte counter is easy to vectorize, but must not overflow. */
            Py_ssize_t n = Py_MIN(end - p, 240);
            unsigned char count = 0;
            for (Py_ssize_t i = 0; i < n; i++) {
                count += (p[i] & 0xc0) != 0x80;
                maxbyte = Py_MAX(maxbyte, p[i]);
            }
            length += count;
            p += n;
        }
        maxchar = unicode_utf8_maxchar_from_byte(data, size, maxbyte,
                                                 &surrogates);
    }
    return _PyUnicode_FromUTF8AndMetadata(data, size, length, maxchar,
                                          surrogates);
}

/* Both offsets must be code point boundaries.  `length` is the number of
   code points between them, or -1 if the caller does not know it. */
static PyObject *
unicode_utf8_slice(PyObject *self, const char *data, Py_ssize_t size,
                   Py_ssize_t start, Py_ssize_t end, Py_ssize_t length)
{
    assert(0 <= start && start <= end && end <= size);
    if (start == 0 && end == size) {
        return unicode_result_unchanged(self);
    }
    if (PyUnicode_IS_ASCII(self)) {
        return _PyUnicode_FromASCII(data + start, end - start);
    }
    data += start;
    size = end - start;
    struct _PyUnicodeObject_state state = _PyASCIIObject_CAST(self)->state;
    if (!state.utf8_storage || state.has_surrogates) {
        /* The bytes of an FSR-primary string are a temporary encoding. */
        if (length < 0) {
            return unicode_utf8_part(data, size);
        }
        return _PyUnicode_FromValidatedUTF8(data, size, length);
    }
    /* No character of the slice is wider than the widest character of the
       string: the scan stops at the first one of that width. */
    const unsigned char *p = (const unsigned char *)data;
    const unsigned char widest = state.kind == PyUnicode_1BYTE_KIND ? 0x80
        : state.kind == PyUnicode_2BYTE_KIND ? 0xc4 : 0xf0;
    unsigned char maxbyte = size > 0 ? p[0] : 0;
    for (Py_ssize_t i = 0; i < size && maxbyte < widest;) {
        Py_ssize_t stop = Py_MIN(size, i + 256);
        for (; i < stop; i++) {
            maxbyte = Py_MAX(maxbyte, p[i]);
        }
    }
    if (maxbyte < 0x80) {
        return _PyUnicode_FromASCII(data, size);
    }
    if (length < 0) {
        length = unicode_utf8_count(p, p + size);
    }
    return _PyUnicode_FromUTF8AndMetadata(
        data, size, length, unicode_utf8_byte_maxchar(maxbyte), 0);
}

Py_ssize_t
_PyUnicode_UTF8OffsetFromIndex(PyObject *str, Py_ssize_t index)
{
    assert(0 <= index && index <= PyUnicode_GET_LENGTH(str));
    if (PyUnicode_IS_ASCII(str)) {
        return index;
    }
    return unicode_utf8_offset(unicode_utf8_object(str), index);
}

Py_ssize_t
_PyUnicode_UTF8IndexFromOffset(PyObject *str, Py_ssize_t offset)
{
    if (PyUnicode_IS_ASCII(str)) {
        assert(0 <= offset && offset <= PyUnicode_GET_LENGTH(str));
        return offset;
    }
    return unicode_utf8_charpos(unicode_utf8_object(str), offset);
}

PyObject *
_PyUnicode_UTF8Slice(PyObject *str, Py_ssize_t start, Py_ssize_t end)
{
    Py_ssize_t size = 0;
    const char *data = unicode_existing_utf8(str, &size);
    if (data == NULL) {
        PyErr_BadInternalCall();
        return NULL;
    }
    assert(0 <= start && start <= end && end <= size);
    /* Never read outside of the string, also without assertions. */
    if (start < 0) {
        start = 0;
    }
    if (end > size) {
        end = size;
    }
    if (start >= end) {
        _Py_RETURN_UNICODE_EMPTY();
    }
    return unicode_utf8_slice(str, data, size, start, end, -1);
}

/* Allocate a non-ASCII result whose metadata is known from its operands. */
static PyCompactUnicodeObject *
unicode_alloc_utf8(Py_ssize_t size, Py_ssize_t length, int kind, int surrogates)
{
    if (size > PY_SSIZE_T_MAX - (Py_ssize_t)sizeof(PyCompactUnicodeObject) - 1) {
        PyErr_NoMemory();
        return NULL;
    }
    PyCompactUnicodeObject *u = PyObject_Malloc(sizeof(*u) + size + 1);
    if (u == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    _PyObject_Init((PyObject *)u, &PyUnicode_Type);
    u->_base.length = length;
    u->_base.hash = -1;
    u->_base.state = (struct _PyUnicodeObject_state) {
        .kind = kind, .compact = 1, .utf8_storage = 1,
        .has_surrogates = surrogates,
    };
    u->utf8_length = size;
    u->fsr = NULL;
    ((char *)(u + 1))[size] = 0;
    return u;
}

/* Return the maximum character class and the surrogate flag of the bytes that
   unicode_existing_utf8() returns or, if there are none, of the characters of
   an FSR-primary string, whose kind may be larger than needed. */
static Py_UCS4
unicode_utf8_metadata(PyObject *str, int *surrogates)
{
    if (PyUnicode_IS_ASCII(str) ||
        _PyASCIIObject_CAST(str)->state.utf8_storage) {
        *surrogates |= _PyASCIIObject_CAST(str)->state.has_surrogates;
        return PyUnicode_MAX_CHAR_VALUE(str);
    }
    if (_PyUnicode_UTF8(str) != NULL) {
        /* Not the FSR: an extension may have written to it since. */
        PyObject *copy = unicode_utf8_object(str);
        *surrogates |= _PyASCIIObject_CAST(copy)->state.has_surrogates;
        /* The copy is never an ASCII string. */
        return PyUnicode_UTF8_LENGTH(copy) == PyUnicode_GET_LENGTH(copy)
            ? 127 : PyUnicode_MAX_CHAR_VALUE(copy);
    }
    unicode_scan reader;
    unicode_scan_init(&reader, str);
    Py_UCS4 maxchar = 0;
    for (Py_ssize_t i = 0; i < PyUnicode_GET_LENGTH(str); i++) {
        Py_UCS4 ch = unicode_scan_next(&reader, i);
        maxchar = Py_MAX(maxchar, ch);
        *surrogates |= Py_UNICODE_IS_SURROGATE(ch);
    }
    return maxchar;
}

static inline PyObject *
unicode_new_utf8(Py_ssize_t size, Py_ssize_t length, Py_UCS4 maxchar,
                 int surrogates, char **data)
{
    PyObject *result;
    if (maxchar < 128) {
        result = PyUnicode_New(length, 127);
        *data = result == NULL ? NULL : (char *)_PyUnicode_GetPrimaryUTF8(result, NULL);
    }
    else {
        PyCompactUnicodeObject *u = unicode_alloc_utf8(
            size, length, maxchar < 256 ? 1 : maxchar < 65536 ? 2 : 4,
            surrogates);
        result = (PyObject *)u;
        *data = u == NULL ? NULL : (char *)(u + 1);
    }
    return result;
}

/* The caller has already scanned the trusted UTF-8/surrogatepass bytes. */
static PyObject *
_PyUnicode_FromUTF8AndMetadata(const char *data, Py_ssize_t size,
                              Py_ssize_t length, Py_UCS4 maxchar, int surrogates)
{
    assert(size >= length && length >= 0);
    if (maxchar < 128) {
        return _PyUnicode_FromASCII(data, length);
    }
    if (length == 1 && maxchar <= 255) {
        const unsigned char *p = (const unsigned char *)data;
        return get_latin1_char((Py_UCS1)unicode_utf8_next(&p));
    }
    char *out;
    PyObject *result = unicode_new_utf8(size, length, maxchar, surrogates, &out);
    if (result == NULL) {
        return NULL;
    }
    memcpy(out, data, size);
    return length < 2 ? unicode_result(result) : result;
}

static Py_UCS4
unicode_utf8_maxchar(const char *data, Py_ssize_t size, int *surrogates)
{
    const unsigned char *p = (const unsigned char *)data;
    unsigned char maxbyte = 0;
    for (Py_ssize_t i = 0; i < size; i++) {
        maxbyte = Py_MAX(maxbyte, p[i]);
    }
    return unicode_utf8_maxchar_from_byte(data, size, maxbyte, surrogates);
}

/* Writer callers already validated the bytes and counted code points. */
PyObject *
_PyUnicode_FromValidatedUTF8(const char *data, Py_ssize_t size, Py_ssize_t length)
{
    assert(size >= length && length >= 0);
    if (size == length) {
        return _PyUnicode_FromASCII(data, length);
    }
    int surrogates;
    Py_UCS4 maxchar = unicode_utf8_maxchar(data, size, &surrogates);
    return _PyUnicode_FromUTF8AndMetadata(data, size, length, maxchar, surrogates);
}

/* Implementation of the "backslashreplace" error handler for 8-bit encodings:
   ASCII, Latin1, UTF-8, etc. */
static char*
backslashreplace(PyBytesWriter *writer, char *str,
                 unicode_scan reader, Py_ssize_t collstart, Py_ssize_t collend)
{
    Py_ssize_t size, i;
    Py_UCS4 ch;
    unicode_scan saved = reader;

    size = 0;
    /* determine replacement size */
    for (i = collstart; i < collend; ++i) {
        Py_ssize_t incr;

        ch = unicode_scan_next(&reader, i);
        if (ch < 0x100)
            incr = 2+2;
        else if (ch < 0x10000)
            incr = 2+4;
        else {
            assert(ch <= MAX_UNICODE);
            incr = 2+8;
        }
        if (size > PY_SSIZE_T_MAX - incr) {
            PyErr_SetString(PyExc_OverflowError,
                            "encoded result is too long for a Python string");
            return NULL;
        }
        size += incr;
    }
    /* subtract preallocated bytes */
    size -= (collend - collstart);

    str = PyBytesWriter_GrowAndUpdatePointer(writer, size, str);
    if (str == NULL) {
        return NULL;
    }

    reader = saved;
    /* generate replacement */
    for (i = collstart; i < collend; ++i) {
        ch = unicode_scan_next(&reader, i);
        *str++ = '\\';
        if (ch >= 0x00010000) {
            *str++ = 'U';
            *str++ = Py_hexdigits[(ch>>28)&0xf];
            *str++ = Py_hexdigits[(ch>>24)&0xf];
            *str++ = Py_hexdigits[(ch>>20)&0xf];
            *str++ = Py_hexdigits[(ch>>16)&0xf];
            *str++ = Py_hexdigits[(ch>>12)&0xf];
            *str++ = Py_hexdigits[(ch>>8)&0xf];
        }
        else if (ch >= 0x100) {
            *str++ = 'u';
            *str++ = Py_hexdigits[(ch>>12)&0xf];
            *str++ = Py_hexdigits[(ch>>8)&0xf];
        }
        else
            *str++ = 'x';
        *str++ = Py_hexdigits[(ch>>4)&0xf];
        *str++ = Py_hexdigits[ch&0xf];
    }
    return str;
}

/* Implementation of the "xmlcharrefreplace" error handler for 8-bit encodings:
   ASCII, Latin1, UTF-8, etc. */
static char*
xmlcharrefreplace(PyBytesWriter *writer, char *str,
                  unicode_scan reader, Py_ssize_t collstart, Py_ssize_t collend)
{
    Py_ssize_t size, i;
    Py_UCS4 ch;
    unicode_scan saved = reader;

    size = 0;
    /* determine replacement size */
    for (i = collstart; i < collend; ++i) {
        Py_ssize_t incr;

        ch = unicode_scan_next(&reader, i);
        if (ch < 10)
            incr = 2+1+1;
        else if (ch < 100)
            incr = 2+2+1;
        else if (ch < 1000)
            incr = 2+3+1;
        else if (ch < 10000)
            incr = 2+4+1;
        else if (ch < 100000)
            incr = 2+5+1;
        else if (ch < 1000000)
            incr = 2+6+1;
        else {
            assert(ch <= MAX_UNICODE);
            incr = 2+7+1;
        }
        if (size > PY_SSIZE_T_MAX - incr) {
            PyErr_SetString(PyExc_OverflowError,
                            "encoded result is too long for a Python string");
            return NULL;
        }
        size += incr;
    }
    /* subtract preallocated bytes */
    size -= (collend - collstart);

    str = PyBytesWriter_GrowAndUpdatePointer(writer, size, str);
    if (str == NULL) {
        return NULL;
    }

    reader = saved;
    /* generate replacement */
    for (i = collstart; i < collend; ++i) {
        // Use snprintf() with a temporary buffer to not write the trailing
        // NUL byte in the writer buffer.
        Py_BUILD_ASSERT(_Py_MAX_UNICODE <= 0x10ffff);
        // len('&#1114111;\0') is 11 bytes.
        char buffer[11];
        Py_UCS4 ch = unicode_scan_next(&reader, i);
        size = snprintf(buffer, sizeof(buffer), "&#%d;", ch);
        assert(4 <= size && (size_t)size <= (sizeof(buffer) - 1));

        memcpy(str, buffer, size);
        str += size;
    }
    return str;
}

/* --- Bloom Filters ----------------------------------------------------- */

/* stuff to implement simple "bloom filters" for Unicode characters.
   to keep things simple, we use a single bitmask, using the least 5
   bits from each unicode characters as the bit index. */

/* the linebreak mask is set up by _PyUnicode_Init() below */

#if LONG_BIT >= 128
#define BLOOM_WIDTH 128
#elif LONG_BIT >= 64
#define BLOOM_WIDTH 64
#elif LONG_BIT >= 32
#define BLOOM_WIDTH 32
#else
#error "LONG_BIT is smaller than 32"
#endif

#define BLOOM_MASK unsigned long

static BLOOM_MASK bloom_linebreak = ~(BLOOM_MASK)0;

#define BLOOM(mask, ch)     ((mask &  (1UL << ((ch) & (BLOOM_WIDTH - 1)))))

#define BLOOM_LINEBREAK(ch)                                             \
    ((ch) < 128U ? ascii_linebreak[(ch)] :                              \
     (BLOOM(bloom_linebreak, (ch)) && Py_UNICODE_ISLINEBREAK(ch)))

/* Compilation of templated routines */

#include "stringlib/ucs1lib.h"
#include "stringlib/fastsearch.h"
#include "stringlib/find.h"
#include "stringlib/replace.h"
#include "stringlib/find_max_char.h"
#include "stringlib/undef.h"

/* ASCII split uses ucs1lib_fastsearch for searching
   and _PyUnicode_FromASCII to create substrings. */
#include "stringlib/asciilib.h"
#include "stringlib/split.h"
#include "stringlib/undef.h"

/* fastsearch() chooses its algorithm from the lengths, which are in bytes
   here: in a long string, it would not search a needle of 2 to 5 non-ASCII
   characters as it does for the same strings in the FSR. */
static Py_NO_INLINE Py_ssize_t
utf8_find_short(const Py_UCS1 *s, Py_ssize_t n, const Py_UCS1 *p, Py_ssize_t m,
                Py_ssize_t maxcount, int mode)
{
    return ucs1lib_default_find(s, n, p, m, maxcount, mode);
}

/* Search of x[0:m], one UTF-8 encoded non-ASCII character (2 <= m <= n),
   in the UTF-8 data s[0:n].  The last byte of a character is its most
   variable one: it is searched with memchr() and the other bytes are
   compared.  Where that byte is frequent (0x81 to 0x83 end most kana), the
   last two bytes are searched together, one word at a time, in a window
   which grows as long as the byte stays frequent. */

#define UTF8_FIND_CUT_OFF 32    /* the byte is frequent if found this near */
#define UTF8_FIND_DENSE (8 * SIZEOF_SIZE_T)     /* first window */

/* True if p[i] == b0 and p[i+1] == b1 for an i < SIZEOF_SIZE_T; k0 and k1
   are these bytes repeated in a word.  Reads p[0:SIZEOF_SIZE_T+1]. */
static inline int
utf8_has_pair(const Py_UCS1 *p, size_t k0, size_t k1)
{
    const size_t ones = (size_t)-1 / 0xff;
    size_t w0, w1;
    memcpy(&w0, p, SIZEOF_SIZE_T);
    memcpy(&w1, p + 1, SIZEOF_SIZE_T);
    w0 = (w0 ^ k0) | (w1 ^ k1);         /* a zero byte for each match */
    return ((w0 - ones) & ~w0 & (ones << 7)) != 0;
}

/* True if x[0:k] ends at p. */
static inline int
utf8_ends_at(const Py_UCS1 *p, const Py_UCS1 *x, Py_ssize_t k)
{
    while (k > 0 && p[-1] == x[k - 1]) {
        p--;
        k--;
    }
    return k == 0;
}

static const Py_UCS1 *
utf8_find_char(const Py_UCS1 *s, Py_ssize_t n, const Py_UCS1 *x, Py_ssize_t m)
{
    const Py_UCS1 b0 = x[m - 2], b1 = x[m - 1];
    const size_t k0 = b0 * ((size_t)-1 / 0xff), k1 = b1 * ((size_t)-1 / 0xff);
    /* b0 is searched in [p, e) */
    const Py_UCS1 *p = s + m - 2, *e = s + n - 1;
    Py_ssize_t dense = UTF8_FIND_DENSE;
    while (p < e) {
        const Py_UCS1 *q = memchr(p + 1, b1, e - p);
        if (q == NULL) {
            return NULL;
        }
        const Py_UCS1 *stop = q - 1;
        if (q - p > UTF8_FIND_CUT_OFF) {
            dense = UTF8_FIND_DENSE;
        }
        else {
            /* b1 is frequent here */
            stop = q + Py_MIN(dense, e - q - SIZEOF_SIZE_T);
            dense += stop - q;
        }
        for (p = q - 1;;) {
            if (p[0] == b0 && utf8_ends_at(p, x, m - 2)) {
                return p - (m - 2);
            }
            p++;
            while (p <= stop && !utf8_has_pair(p, k0, k1)) {
                p += SIZEOF_SIZE_T;
            }
            if (p > stop) {
                break;
            }
            while (p[0] != b0 || p[1] != b1) {
                p++;
            }
        }
    }
    return NULL;
}

/* Count the occurrences of x[0:m], one non-ASCII character.  Where there is
   one, the next one is often near: the two to four bytes of the character
   are then compared at each of the next offsets, without stopping at the
   matches. */
static Py_ssize_t
utf8_count_char(const Py_UCS1 *s, Py_ssize_t n, const Py_UCS1 *x, Py_ssize_t m,
                Py_ssize_t maxcount)
{
    const Py_UCS1 b0 = x[0], b1 = x[1], b2 = x[m - 2], b3 = x[m - 1];
    const Py_UCS1 *e = s + n, *q;
    Py_ssize_t count = 0;
    while (count < maxcount && (q = utf8_find_char(s, e - s, x, m)) != NULL) {
        count++;
        s = q + m;
        /* A byte counter is easy to vectorize, but must not overflow. */
        Py_ssize_t block = Py_MIN(e - s - (m - 1), 240);
        if (block >= 64 && maxcount == PY_SSIZE_T_MAX) {
            const Py_UCS1 *s1 = s + 1, *s2 = s + m - 2, *s3 = s + m - 1;
            unsigned char found = 0;
            for (Py_ssize_t i = 0; i < block; i++) {
                found += (s[i] == b0) & (s1[i] == b1)
                         & (s2[i] == b2) & (s3[i] == b3);
            }
            count += found;
            s += block;
        }
    }
    return count;
}

static const Py_UCS1 *
utf8_rfind_char(const Py_UCS1 *s, Py_ssize_t n, const Py_UCS1 *x, Py_ssize_t m)
{
    const Py_UCS1 b0 = x[m - 2], b1 = x[m - 1];
    const size_t k0 = b0 * ((size_t)-1 / 0xff), k1 = b1 * ((size_t)-1 / 0xff);
    /* b0 is searched in [b, p) */
    const Py_UCS1 *b = s + m - 2, *p = s + n - 1;
    Py_ssize_t dense = UTF8_FIND_DENSE;
    while (p > b) {
        Py_ssize_t i = ucs1lib_rfind_char(b + 1, p - b, b1);
        if (i < 0) {
            return NULL;
        }
        const Py_UCS1 *q = b + i, *stop = q + 1;
        if (p - q > UTF8_FIND_CUT_OFF) {
            dense = UTF8_FIND_DENSE;
        }
        else {
            /* b1 is frequent here */
            stop = q - Py_MIN(dense, q - b - SIZEOF_SIZE_T);
            dense += q - stop;
        }
        for (p = q;;) {
            if (p[0] == b0 && utf8_ends_at(p, x, m - 2)) {
                return p - (m - 2);
            }
            while (p >= stop && !utf8_has_pair(p - SIZEOF_SIZE_T, k0, k1)) {
                p -= SIZEOF_SIZE_T;
            }
            if (p < stop) {
                break;
            }
            do {
                p--;
            } while (p[0] != b0 || p[1] != b1);
        }
    }
    return NULL;
}

const char *
_PyUnicode_UTF8FindChar(const char *s, Py_ssize_t n,
                        const char *x, Py_ssize_t m, int direction)
{
    const Py_UCS1 *p = (const Py_UCS1 *)s, *q = (const Py_UCS1 *)x;
    if (m == 1) {
        Py_ssize_t pos = direction > 0 ? ucs1lib_find_char(p, n, q[0])
                                       : ucs1lib_rfind_char(p, n, q[0]);
        return pos < 0 ? NULL : s + pos;
    }
    if (n < m) {
        return NULL;
    }
    return (const char *)(direction > 0 ? utf8_find_char(p, n, q, m)
                                        : utf8_rfind_char(p, n, q, m));
}

/* Search of UTF-8 data: one non-ASCII character is searched with the
   functions above, anything else as bytes. */
static inline Py_ALWAYS_INLINE Py_ssize_t
utf8lib_fastsearch(const Py_UCS1 *s, Py_ssize_t n,
                   const Py_UCS1 *p, Py_ssize_t m,
                   Py_ssize_t maxcount, int mode)
{
    if (n < m || m < 2 || m != unicode_utf8_width(p[0])) {
        if (n >= 30000 && 6 <= m && m <= 5 * 4 && mode != FAST_RSEARCH
            && maxcount != 0 && unicode_utf8_count(p, p + m) < 6) {
            return utf8_find_short(s, n, p, m, maxcount, mode);
        }
        return ucs1lib_fastsearch(s, n, p, m, maxcount, mode);
    }
    if (mode == FAST_COUNT) {
        return utf8_count_char(s, n, p, m, maxcount);
    }
    const Py_UCS1 *q = mode == FAST_SEARCH ? utf8_find_char(s, n, p, m)
                                           : utf8_rfind_char(s, n, p, m);
    return q == NULL ? -1 : q - s;
}

/* Byte-oriented templates are used for UTF-8 data. */
#include "stringlib/ucs1lib.h"
#undef FASTSEARCH
#undef STRINGLIB
#undef STRINGLIB_NEW
#define FASTSEARCH utf8lib_fastsearch
#define STRINGLIB(F) utf8lib_##F
#define STRINGLIB_NEW(data, size) \
    unicode_utf8_part((const char *)(data), (size))
#include "stringlib/count.h"
#include "stringlib/find.h"
#include "stringlib/split.h"
#include "stringlib/undef.h"

/* --- Unicode Object ----------------------------------------------------- */

static inline Py_ssize_t
findchar(const void *s, int kind,
         Py_ssize_t size, Py_UCS4 ch,
         int direction)
{
    switch (kind) {
    case PyUnicode_1BYTE_KIND:
        if ((Py_UCS1) ch != ch)
            return -1;
        if (direction > 0)
            return ucs1lib_find_char((const Py_UCS1 *) s, size, (Py_UCS1) ch);
        else
            return ucs1lib_rfind_char((const Py_UCS1 *) s, size, (Py_UCS1) ch);
    case PyUnicode_2BYTE_KIND:
    case PyUnicode_4BYTE_KIND:
        /* Only a FSR-primary string or a few characters are searched here. */
        if (direction > 0) {
            for (Py_ssize_t i = 0; i < size; i++) {
                if (PyUnicode_READ(kind, s, i) == ch) {
                    return i;
                }
            }
        }
        else {
            for (Py_ssize_t i = size - 1; i >= 0; i--) {
                if (PyUnicode_READ(kind, s, i) == ch) {
                    return i;
                }
            }
        }
        return -1;
    default:
        Py_UNREACHABLE();
    }
}

#ifdef Py_DEBUG
/* Fill the data of a Unicode string with invalid characters to detect bugs
   earlier.

   _PyUnicode_CheckConsistency(str, 1) detects invalid characters, at least for
   ASCII and UCS-4 strings. U+00FF is invalid in ASCII and U+FFFFFFFF is an
   invalid character in Unicode 6.0. */
static void
unicode_fill_invalid(PyObject *unicode, Py_ssize_t old_length)
{
    int kind = PyUnicode_KIND(unicode);
    Py_UCS1 *data = PyUnicode_1BYTE_DATA(unicode);
    Py_ssize_t length = _PyUnicode_LENGTH(unicode);
    if (length <= old_length)
        return;
    memset(data + old_length * kind, 0xff, (length - old_length) * kind);
}
#endif

static PyObject*
resize_copy(PyObject *unicode, Py_ssize_t length)
{
    Py_ssize_t copy_length;
    PyObject *copy;

    copy = PyUnicode_New(length, PyUnicode_MAX_CHAR_VALUE(unicode));
    if (copy == NULL)
        return NULL;

    copy_length = Py_MIN(length, PyUnicode_GET_LENGTH(unicode));
    (void)_copy_characters(copy, 0, unicode, 0, copy_length);
    return copy;
}

static PyObject*
resize_compact(PyObject *unicode, Py_ssize_t length)
{
    Py_ssize_t char_size;
    Py_ssize_t struct_size;
    Py_ssize_t new_size;
    PyObject *new_unicode;
#ifdef Py_DEBUG
    Py_ssize_t old_length = _PyUnicode_LENGTH(unicode);
#endif

    if (!_PyUnicode_IsModifiable(unicode)) {
        PyObject *copy = resize_copy(unicode, length);
        if (copy == NULL) {
            return NULL;
        }
        Py_DECREF(unicode);
        return copy;
    }
    assert(PyUnicode_IS_COMPACT(unicode));

    char_size = PyUnicode_KIND(unicode);
    if (PyUnicode_IS_ASCII(unicode))
        struct_size = sizeof(PyASCIIObject);
    else
        struct_size = sizeof(PyCompactUnicodeObject);

    if (length > ((PY_SSIZE_T_MAX - struct_size) / char_size - 1)) {
        PyErr_NoMemory();
        return NULL;
    }
    new_size = (struct_size + (length + 1) * char_size);

    assert(!_PyUnicode_HAS_UTF8_MEMORY(unicode));
#ifdef Py_TRACE_REFS
    _Py_ForgetReference(unicode);
#endif
    _PyReftracerTrack(unicode, PyRefTracer_DESTROY);

    new_unicode = (PyObject *)PyObject_Realloc(unicode, new_size);
    if (new_unicode == NULL) {
        _Py_NewReferenceNoTotal(unicode);
        PyErr_NoMemory();
        return NULL;
    }
    unicode = new_unicode;
    _Py_NewReferenceNoTotal(unicode);

    _PyUnicode_LENGTH(unicode) = length;
#ifdef Py_DEBUG
    unicode_fill_invalid(unicode, old_length);
#endif
    PyUnicode_WRITE(PyUnicode_KIND(unicode), PyUnicode_DATA(unicode),
                    length, 0);
    assert(_PyUnicode_CheckConsistency(unicode, 0));
    return unicode;
}

static int
resize_inplace(PyObject *unicode, Py_ssize_t length)
{
    assert(!PyUnicode_IS_COMPACT(unicode));
    assert(Py_REFCNT(unicode) == 1);

    Py_ssize_t new_size;
    Py_ssize_t char_size;
    int share_utf8;
    void *data;
#ifdef Py_DEBUG
    Py_ssize_t old_length = _PyUnicode_LENGTH(unicode);
#endif

    data = _PyUnicode_DATA_ANY(unicode);
    char_size = PyUnicode_KIND(unicode);
    share_utf8 = _PyUnicode_SHARE_UTF8(unicode);

    if (length > (PY_SSIZE_T_MAX / char_size - 1)) {
        PyErr_NoMemory();
        return -1;
    }
    new_size = (length + 1) * char_size;

    assert(!_PyUnicode_HAS_UTF8_MEMORY(unicode));
    data = PyMem_Realloc(data, new_size);
    if (data == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    _PyUnicode_DATA_ANY(unicode) = data;
    if (share_utf8) {
        PyUnicode_SET_UTF8_LENGTH(unicode, length);
        PyUnicode_SET_UTF8(unicode, data);
    }
    _PyUnicode_LENGTH(unicode) = length;
    PyUnicode_WRITE(PyUnicode_KIND(unicode), data, length, 0);
#ifdef Py_DEBUG
    unicode_fill_invalid(unicode, old_length);
#endif

    /* check for integer overflow */
    if (length > PY_SSIZE_T_MAX / (Py_ssize_t)sizeof(wchar_t) - 1) {
        PyErr_NoMemory();
        return -1;
    }
    assert(_PyUnicode_CheckConsistency(unicode, 0));
    return 0;
}

static const char*
unicode_kind_name(PyObject *unicode)
{
    /* don't check consistency: unicode_kind_name() is called from
       _PyUnicode_Dump() */
    if (!PyUnicode_IS_COMPACT(unicode))
    {
        switch (PyUnicode_KIND(unicode))
        {
        case PyUnicode_1BYTE_KIND:
            if (PyUnicode_IS_ASCII(unicode))
                return "legacy ascii";
            else
                return "legacy latin1";
        case PyUnicode_2BYTE_KIND:
            return "legacy UCS2";
        case PyUnicode_4BYTE_KIND:
            return "legacy UCS4";
        default:
            return "<legacy invalid kind>";
        }
    }
    switch (PyUnicode_KIND(unicode)) {
    case PyUnicode_1BYTE_KIND:
        if (PyUnicode_IS_ASCII(unicode))
            return "ascii";
        else
            return "latin1";
    case PyUnicode_2BYTE_KIND:
        return "UCS2";
    case PyUnicode_4BYTE_KIND:
        return "UCS4";
    default:
        return "<invalid compact kind>";
    }
}

#ifdef Py_DEBUG
/* Functions wrapping macros for use in debugger */
const char *_PyUnicode_utf8(void *unicode_raw){
    PyObject *unicode = _PyObject_CAST(unicode_raw);
    return PyUnicode_UTF8(unicode);
}

const void *_PyUnicode_compact_data(void *unicode_raw) {
    PyObject *unicode = _PyObject_CAST(unicode_raw);
    return _PyUnicode_COMPACT_DATA(unicode);
}
const void *_PyUnicode_data(void *unicode_raw) {
    PyObject *unicode = _PyObject_CAST(unicode_raw);
    printf("obj %p\n", (void*)unicode);
    printf("compact %d\n", PyUnicode_IS_COMPACT(unicode));
    printf("compact ascii %d\n", PyUnicode_IS_COMPACT_ASCII(unicode));
    printf("ascii op %p\n", (void*)(_PyASCIIObject_CAST(unicode) + 1));
    if (!PyUnicode_IS_COMPACT_ASCII(unicode)) {
        printf("compact op %p\n", (void*)(_PyCompactUnicodeObject_CAST(unicode) + 1));
        printf("compact data %p\n", _PyUnicode_COMPACT_DATA(unicode));
    }
    return PyUnicode_DATA(unicode);
}

void
_PyUnicode_Dump(PyObject *op)
{
    PyASCIIObject *ascii = _PyASCIIObject_CAST(op);

    printf("%s: len=%zu", unicode_kind_name(op), ascii->length);

    if (!ascii->state.ascii) {
        Py_ssize_t size = 0;
        const char *utf8 = unicode_existing_utf8(op, &size);
        if (utf8 == NULL) {
            printf(", utf8=NULL");
        }
        else {
            printf(", utf8=%p", (void *)utf8);
        }
        printf(" (%zu)", size);
    }
    const void *data = _PyUnicode_GetPrimaryUTF8(op, NULL);
    printf(", data=%p\n", data != NULL ? data : PyUnicode_DATA(op));
    fflush(stdout);
}
#endif


PyObject *
PyUnicode_New(Py_ssize_t size, Py_UCS4 maxchar)
{
    /* Optimization for empty strings */
    if (size == 0) {
        return _PyUnicode_GetEmpty();
    }

    PyObject *obj;
    PyCompactUnicodeObject *unicode;
    void *data = NULL;
    int kind;
    int is_ascii;
    Py_ssize_t char_size;
    Py_ssize_t struct_size;

    is_ascii = 0;
    struct_size = sizeof(PyCompactUnicodeObject);
    if (maxchar < 128) {
        kind = PyUnicode_1BYTE_KIND;
        char_size = 1;
        is_ascii = 1;
        struct_size = sizeof(PyASCIIObject);
    }
    else if (maxchar < 256) {
        kind = PyUnicode_1BYTE_KIND;
        char_size = 1;
    }
    else if (maxchar < 65536) {
        kind = PyUnicode_2BYTE_KIND;
        char_size = 2;
    }
    else {
        if (maxchar > MAX_UNICODE) {
            PyErr_SetString(PyExc_SystemError,
                            "invalid maximum character passed to PyUnicode_New");
            return NULL;
        }
        kind = PyUnicode_4BYTE_KIND;
        char_size = 4;
    }

    /* Ensure we won't overflow the size. */
    if (size < 0) {
        PyErr_SetString(PyExc_SystemError,
                        "Negative size passed to PyUnicode_New");
        return NULL;
    }
    if (size > ((PY_SSIZE_T_MAX - struct_size) / char_size - 1))
        return PyErr_NoMemory();

    /* Duplicated allocation code from _PyObject_New() instead of a call to
     * PyObject_New() so we are able to allocate space for the object and
     * it's data buffer.
     */
    obj = (PyObject *) PyObject_Malloc(is_ascii
        ? (size_t)(struct_size + size + 1) : sizeof(PyUnicodeObject));
    if (obj == NULL) {
        return PyErr_NoMemory();
    }
    if (!is_ascii) {
        data = PyMem_Malloc((size + 1) * char_size);
        if (data == NULL) {
            PyObject_Free(obj);
            return PyErr_NoMemory();
        }
        ((PyUnicodeObject *)obj)->data.any = data;
    }
    _PyObject_Init(obj, &PyUnicode_Type);

    unicode = (PyCompactUnicodeObject *)obj;
    if (is_ascii)
        data = ((PyASCIIObject*)obj) + 1;
    _PyUnicode_LENGTH(unicode) = size;
    _PyUnicode_HASH(unicode) = -1;
    _PyUnicode_STATE(unicode).interned = 0;
    _PyUnicode_STATE(unicode).kind = kind;
    _PyUnicode_STATE(unicode).compact = is_ascii;
    _PyUnicode_STATE(unicode).ascii = is_ascii;
    _PyUnicode_STATE(unicode).statically_allocated = 0;
    _PyUnicode_STATE(unicode).utf8_storage = 0;
    _PyUnicode_STATE(unicode).has_surrogates = 0;
    if (is_ascii) {
        ((char*)data)[size] = 0;
    }
    else if (kind == PyUnicode_1BYTE_KIND) {
        ((char*)data)[size] = 0;
        unicode->utf8 = NULL;
        unicode->utf8_length = 0;
    }
    else {
        unicode->utf8 = NULL;
        unicode->utf8_length = 0;
        if (kind == PyUnicode_2BYTE_KIND)
            ((Py_UCS2*)data)[size] = 0;
        else /* kind == PyUnicode_4BYTE_KIND */
            ((Py_UCS4*)data)[size] = 0;
    }
#ifdef Py_DEBUG
    unicode_fill_invalid((PyObject*)unicode, 0);
#endif
    assert(_PyUnicode_CheckConsistency((PyObject*)unicode, 0));
    return obj;
}

static int
unicode_check_modifiable(PyObject *unicode)
{
    if (_PyASCIIObject_CAST(unicode)->state.utf8_storage) {
        abort();
    }
    if (!_PyUnicode_IsModifiable(unicode)) {
        PyErr_SetString(PyExc_SystemError,
                        "Cannot modify a string currently used");
        return -1;
    }
    return 0;
}

static int
_copy_characters(PyObject *to, Py_ssize_t to_start,
                 PyObject *from, Py_ssize_t from_start,
                 Py_ssize_t how_many)
{
    int from_kind, to_kind;
    const void *from_data;
    void *to_data;

    assert(0 <= how_many);
    assert(0 <= from_start);
    assert(0 <= to_start);
    assert(PyUnicode_Check(from));
    assert(from_start + how_many <= PyUnicode_GET_LENGTH(from));

    assert(to == NULL || PyUnicode_Check(to));

    if (how_many == 0) {
        return 0;
    }

    assert(to != NULL);
    assert(to_start + how_many <= PyUnicode_GET_LENGTH(to));

    if (_PyASCIIObject_CAST(from)->state.utf8_storage &&
        unicode_cached_fsr(from) == NULL) {
        assert(!_PyASCIIObject_CAST(to)->state.utf8_storage);
        to_kind = PyUnicode_KIND(to);
        to_data = PyUnicode_DATA(to);
        Py_ssize_t offset = unicode_utf8_offset(from, from_start);
        Py_UCS4 maxchar = PyUnicode_MAX_CHAR_VALUE(to);
        for (Py_ssize_t i = 0; i < how_many; i++) {
            Py_UCS4 ch = unicode_next_codepoint(from, &offset);
            if (ch > maxchar) {
                return -1;
            }
            PyUnicode_WRITE(to_kind, to_data, to_start + i, ch);
        }
        return 0;
    }
    from_kind = PyUnicode_KIND(from);
    from_data = PyUnicode_DATA(from);
    to_kind = PyUnicode_KIND(to);
    to_data = PyUnicode_DATA(to);

    if (from_kind == to_kind) {
        if (!PyUnicode_IS_ASCII(from) && PyUnicode_IS_ASCII(to)) {
            /* Writing Latin-1 characters into an ASCII string requires to
               check that all written characters are pure ASCII */
            Py_UCS4 max_char;
            max_char = ucs1lib_find_max_char(from_data,
                                             (const Py_UCS1*)from_data + how_many);
            if (max_char >= 128)
                return -1;
        }
        memcpy((char*)to_data + to_kind * to_start,
                  (const char*)from_data + from_kind * from_start,
                  to_kind * how_many);
    }
    else if (from_kind == PyUnicode_1BYTE_KIND
             && to_kind == PyUnicode_2BYTE_KIND)
    {
        _PyUnicode_CONVERT_BYTES(
            Py_UCS1, Py_UCS2,
            PyUnicode_1BYTE_DATA(from) + from_start,
            PyUnicode_1BYTE_DATA(from) + from_start + how_many,
            PyUnicode_2BYTE_DATA(to) + to_start
            );
    }
    else if (from_kind == PyUnicode_1BYTE_KIND
             && to_kind == PyUnicode_4BYTE_KIND)
    {
        _PyUnicode_CONVERT_BYTES(
            Py_UCS1, Py_UCS4,
            PyUnicode_1BYTE_DATA(from) + from_start,
            PyUnicode_1BYTE_DATA(from) + from_start + how_many,
            PyUnicode_4BYTE_DATA(to) + to_start
            );
    }
    else if (from_kind == PyUnicode_2BYTE_KIND
             && to_kind == PyUnicode_4BYTE_KIND)
    {
        _PyUnicode_CONVERT_BYTES(
            Py_UCS2, Py_UCS4,
            PyUnicode_2BYTE_DATA(from) + from_start,
            PyUnicode_2BYTE_DATA(from) + from_start + how_many,
            PyUnicode_4BYTE_DATA(to) + to_start
            );
    }
    else {
        assert (PyUnicode_MAX_CHAR_VALUE(from) > PyUnicode_MAX_CHAR_VALUE(to));
        const Py_UCS4 to_maxchar = PyUnicode_MAX_CHAR_VALUE(to);
        Py_UCS4 ch;
        Py_ssize_t i;

        for (i=0; i < how_many; i++) {
            ch = PyUnicode_READ(from_kind, from_data, from_start + i);
            if (ch > to_maxchar)
                return -1;
            PyUnicode_WRITE(to_kind, to_data, to_start + i, ch);
        }
    }
    return 0;
}

Py_ssize_t
PyUnicode_CopyCharacters(PyObject *to, Py_ssize_t to_start,
                         PyObject *from, Py_ssize_t from_start,
                         Py_ssize_t how_many)
{
    int err;

    if (!PyUnicode_Check(from) || !PyUnicode_Check(to)) {
        PyErr_BadInternalCall();
        return -1;
    }

    if ((size_t)from_start > (size_t)PyUnicode_GET_LENGTH(from)) {
        PyErr_SetString(PyExc_IndexError, "string index out of range");
        return -1;
    }
    if ((size_t)to_start > (size_t)PyUnicode_GET_LENGTH(to)) {
        PyErr_SetString(PyExc_IndexError, "string index out of range");
        return -1;
    }
    if (how_many < 0) {
        PyErr_SetString(PyExc_SystemError, "how_many cannot be negative");
        return -1;
    }
    how_many = Py_MIN(PyUnicode_GET_LENGTH(from)-from_start, how_many);
    if (to_start + how_many > PyUnicode_GET_LENGTH(to)) {
        PyErr_Format(PyExc_SystemError,
                     "Cannot write %zi characters at %zi "
                     "in a string of %zi characters",
                     how_many, to_start, PyUnicode_GET_LENGTH(to));
        return -1;
    }

    if (how_many == 0)
        return 0;

    if (unicode_check_modifiable(to))
        return -1;

    err = _copy_characters(to, to_start, from, from_start, how_many);
    if (err) {
        PyErr_Format(PyExc_SystemError,
                     "Cannot copy %s characters "
                     "into a string of %s characters",
                     unicode_kind_name(from),
                     unicode_kind_name(to));
        return -1;
    }
    return how_many;
}


static void
unicode_invalid_character(PyObject *exc, Py_UCS4 ch)
{
    PyErr_Format(exc,
                 "character U+%x is not in range [U+0000; U+%x]",
                 ch, MAX_UNICODE);
}


static void
unicode_dealloc(PyObject *unicode)
{
#ifdef Py_DEBUG
    if (!unicode_is_finalizing() && unicode_is_singleton(unicode)) {
        _Py_FatalRefcountError("deallocating an Unicode singleton");
    }
#endif
    if (_PyUnicode_STATE(unicode).statically_allocated) {
        /* This should never get called, but we also don't want to SEGV if
        * we accidentally decref an immortal string out of existence. Since
        * the string is an immortal object, just re-set the reference count.
        */
#ifdef Py_DEBUG
        Py_UNREACHABLE();
#endif
        _Py_SetImmortal(unicode);
        return;
    }
    switch (_PyUnicode_STATE(unicode).interned) {
        case SSTATE_NOT_INTERNED:
            break;
        case SSTATE_INTERNED_MORTAL:
            /* Remove the object from the intern dict.
             * Before doing so, we set the refcount to 2: the key and value
             * in the interned_dict.
             */
            assert(Py_REFCNT(unicode) == 0);
            Py_SET_REFCNT(unicode, 2);
#ifdef Py_REF_DEBUG
            /* let's be pedantic with the ref total */
            _Py_IncRefTotal(_PyThreadState_GET());
            _Py_IncRefTotal(_PyThreadState_GET());
#endif
            PyInterpreterState *interp = _PyInterpreterState_GET();
            PyObject *interned = get_interned_dict(interp);
            assert(interned != NULL);
            PyObject *popped;
            int r = PyDict_Pop(interned, unicode, &popped);
            if (r == -1) {
                PyErr_FormatUnraisable("Exception ignored while "
                                       "removing an interned string %R",
                                       unicode);
                // We don't know what happened to the string. It's probably
                // best to leak it:
                // - if it was popped, there are no more references to it
                //   so it can't cause trouble (except wasted memory)
                // - if it wasn't popped, it'll remain interned
                _Py_SetImmortal(unicode);
                _PyUnicode_STATE(unicode).interned = SSTATE_INTERNED_IMMORTAL;
                return;
            }
            if (r == 0) {
                // The interned string was not found in the interned_dict.
#ifdef Py_DEBUG
                Py_UNREACHABLE();
#endif
                _Py_SetImmortal(unicode);
                return;
            }
            // Successfully popped.
            assert(popped == unicode);
            // Only our `popped` reference should be left; remove it too.
            assert(Py_REFCNT(unicode) == 1);
            Py_SET_REFCNT(unicode, 0);
#ifdef Py_REF_DEBUG
            /* let's be pedantic with the ref total */
            _Py_DecRefTotal(_PyThreadState_GET());
#endif
            break;
        default:
            // As with `statically_allocated` above.
#ifdef Py_REF_DEBUG
            Py_UNREACHABLE();
#endif
            _Py_SetImmortal(unicode);
            return;
    }
    if (_PyASCIIObject_CAST(unicode)->state.utf8_storage &&
        !_PyASCIIObject_CAST(unicode)->state.statically_allocated) {
        unicode_clear_caches(unicode);
    }
    if (_PyUnicode_HAS_UTF8_MEMORY(unicode)) {
        Py_DECREF(unicode_utf8_object(unicode));
    }
    if (!PyUnicode_IS_COMPACT(unicode) && _PyUnicode_DATA_ANY(unicode)) {
        PyMem_Free(_PyUnicode_DATA_ANY(unicode));
    }

    Py_TYPE(unicode)->tp_free(unicode);
}

#ifdef Py_DEBUG
static int
unicode_is_singleton(PyObject *unicode)
{
    if (unicode == &_Py_STR(empty)) {
        return 1;
    }

    PyASCIIObject *ascii = _PyASCIIObject_CAST(unicode);
    if (ascii->length == 1) {
        Py_UCS4 ch = PyUnicode_READ_CHAR(unicode, 0);
        if (ch < 256 && LATIN1(ch) == unicode) {
            return 1;
        }
    }
    return 0;
}
#endif

int
_PyUnicode_IsModifiable(PyObject *unicode)
{
    assert(_PyUnicode_CHECK(unicode));
    if (_PyASCIIObject_CAST(unicode)->state.utf8_storage) {
        return 0;
    }
    if (!PyUnicode_CheckExact(unicode))
        return 0;
    // On Free Threading, this test fails if called from a thread other
    // than the one which created the str object.
    if (!_PyObject_IsUniquelyReferenced(unicode))
        return 0;
    if (PyUnicode_HASH(unicode) != -1)
        return 0;
    if (PyUnicode_CHECK_INTERNED(unicode))
        return 0;
    if (_PyUnicode_HAS_UTF8_MEMORY(unicode)) {
        return 0;
    }
#ifdef Py_DEBUG
    /* singleton refcount is greater than 1 */
    assert(!unicode_is_singleton(unicode));
#endif
    return 1;
}

static int
unicode_resize(PyObject **p_unicode, Py_ssize_t length)
{
    PyObject *unicode;
    Py_ssize_t old_length;

    assert(p_unicode != NULL);
    unicode = *p_unicode;

    assert(unicode != NULL);
    assert(PyUnicode_Check(unicode));
    assert(0 <= length);

    old_length = PyUnicode_GET_LENGTH(unicode);
    if (old_length == length)
        return 0;

    if (length == 0) {
        PyObject *empty = _PyUnicode_GetEmpty();
        Py_SETREF(*p_unicode, empty);
        return 0;
    }

    if (!_PyUnicode_IsModifiable(unicode)) {
        PyObject *copy = resize_copy(unicode, length);
        if (copy == NULL)
            return -1;
        Py_SETREF(*p_unicode, copy);
        return 0;
    }

    if (PyUnicode_IS_COMPACT(unicode)) {
        PyObject *new_unicode = resize_compact(unicode, length);
        if (new_unicode == NULL)
            return -1;
        *p_unicode = new_unicode;
        return 0;
    }
    return resize_inplace(unicode, length);
}

int
PyUnicode_Resize(PyObject **p_unicode, Py_ssize_t length)
{
    PyObject *unicode;
    if (p_unicode == NULL) {
        PyErr_BadInternalCall();
        return -1;
    }
    unicode = *p_unicode;
    if (unicode == NULL || !PyUnicode_Check(unicode) || length < 0)
    {
        PyErr_BadInternalCall();
        return -1;
    }
    return unicode_resize(p_unicode, length);
}

static PyObject*
get_latin1_char(Py_UCS1 ch)
{
    PyObject *o = LATIN1(ch);
    return o;
}

/* Out of line, so that callers of unicode_char() only pay for a comparison
   when the character has a singleton. */
static Py_NO_INLINE PyObject *
unicode_char_alloc(Py_UCS4 ch)
{
    if (ch > MAX_UNICODE) {
        unicode_invalid_character(PyExc_SystemError, ch);
        return NULL;
    }
    Py_ssize_t size = ch < 0x800 ? 2 : ch < 0x10000 ? 3 : 4;
    char *data;
    PyObject *unicode = unicode_new_utf8(size, 1, ch,
                                        Py_UNICODE_IS_SURROGATE(ch), &data);
    if (unicode == NULL) {
        return NULL;
    }
    _PyUnicode_WriteUTF8Char((unsigned char *)data, ch);
    assert(_PyUnicode_CheckConsistency(unicode, 1));
    return unicode;
}

static inline PyObject *
unicode_char(Py_UCS4 ch)
{
    if (ch < 256) {
        return get_latin1_char(ch);
    }
    return unicode_char_alloc(ch);
}


/* UCS-4 preserves individual surrogates; a 16-bit wchar_t input combines
   valid pairs, as required by PyUnicode_FromWideChar(). */
static inline Py_UCS4
unicode_read_wide(const void *data, int kind, Py_ssize_t size,
                  Py_ssize_t *index, int join_surrogates)
{
    Py_UCS4 ch = PyUnicode_READ(kind, data, (*index)++);
    if (join_surrogates && Py_UNICODE_IS_HIGH_SURROGATE(ch) && *index < size) {
        Py_UCS4 low = PyUnicode_READ(kind, data, *index);
        if (Py_UNICODE_IS_LOW_SURROGATE(low)) {
            (*index)++;
            ch = Py_UNICODE_JOIN_SURROGATES(ch, low);
        }
    }
    return ch;
}

/* Inlined so that kind and join_surrogates are constants in each caller. */
static inline Py_ALWAYS_INLINE int
unicode_writer_write_wide(_PyUnicodeWriter *writer, const void *data,
                          int kind, Py_ssize_t size, int join_surrogates)
{
    if (size > PY_SSIZE_T_MAX / 4) {
        PyErr_NoMemory();
        return -1;
    }
    Py_ssize_t bytes = 0, length = 0;
    Py_UCS4 maxchar = 0;
    for (Py_ssize_t i = 0; i < size; length++) {
        Py_UCS4 ch = unicode_read_wide(data, kind, size, &i, join_surrogates);
        maxchar = Py_MAX(maxchar, ch);
        bytes += 1 + (ch >= 0x80) + (ch >= 0x800) + (ch >= 0x10000);
    }
    if (maxchar > _Py_MAX_UNICODE) {
        PyErr_Format(PyExc_ValueError,
                     "character U+%x is not in range [U+0000; U+%x]",
                     maxchar, _Py_MAX_UNICODE);
        return -1;
    }
    if (bytes == 0)
        return 0;
    if (_PyUnicodeWriter_PrepareUTF8(writer, bytes) < 0)
        return -1;
    unsigned char *out = (unsigned char *)_PyUnicodeWriter_UTF8Data(writer);
    for (Py_ssize_t i = 0; i < size; ) {
        Py_UCS4 ch = unicode_read_wide(data, kind, size, &i, join_surrogates);
        out = _PyUnicode_WriteUTF8Char(out, ch);
    }
    _PyUnicodeWriter_AdvanceUTF8(writer, bytes, length);
    return 0;
}


PyObject *
PyUnicode_FromWideChar(const wchar_t *u, Py_ssize_t size)
{
    if (u == NULL && size != 0) {
        PyErr_BadInternalCall();
        return NULL;
    }

    if (size == -1) {
        size = wcslen(u);
    }
    else if (size < 0) {
        PyErr_SetString(PyExc_SystemError, "Negative size passed to PyUnicode_New");
        return NULL;
    }

    /* If the Unicode data is known at construction time, we can apply
       some optimizations which share commonly used objects. */

    /* Optimization for empty strings */
    if (size == 0)
        _Py_RETURN_UNICODE_EMPTY();

#ifdef HAVE_NON_UNICODE_WCHAR_T_REPRESENTATION
    /* Oracle Solaris uses non-Unicode internal wchar_t form for
       non-Unicode locales and hence needs conversion to UCS-4 first. */
    if (_Py_LocaleUsesNonUnicodeWchar()) {
        wchar_t* converted = _Py_DecodeNonUnicodeWchar(u, size);
        if (!converted) {
            return NULL;
        }
        PyObject *unicode = _PyUnicode_FromUCS4(converted, size);
        PyMem_Free(converted);
        return unicode;
    }
#endif

    /* Single character Unicode objects in the Latin-1 range are
       shared when using this constructor */
    if (size == 1 && (Py_UCS4)*u < 256)
        return get_latin1_char((unsigned char)*u);

    _PyUnicodeWriter writer;
    _PyUnicodeWriter_Init(&writer);
    if (PyUnicodeWriter_WriteWideChar((PyUnicodeWriter *)&writer, u, size) < 0) {
        _PyUnicodeWriter_Dealloc(&writer);
        return NULL;
    }
    return _PyUnicodeWriter_Finish(&writer);
}


int
PyUnicodeWriter_WriteWideChar(PyUnicodeWriter *pub_writer,
                              const wchar_t *str,
                              Py_ssize_t size)
{
    _PyUnicodeWriter *writer = (_PyUnicodeWriter *)pub_writer;

    if (size < 0) {
        size = wcslen(str);
    }

    if (size == 0) {
        return 0;
    }

#ifdef HAVE_NON_UNICODE_WCHAR_T_REPRESENTATION
    /* Oracle Solaris uses non-Unicode internal wchar_t form for
       non-Unicode locales and hence needs conversion to UCS-4 first. */
    if (_Py_LocaleUsesNonUnicodeWchar()) {
        wchar_t* converted = _Py_DecodeNonUnicodeWchar(str, size);
        if (!converted) {
            return -1;
        }

        int res = PyUnicodeWriter_WriteUCS4(pub_writer, converted, size);
        PyMem_Free(converted);
        return res;
    }
#endif

    return unicode_writer_write_wide(writer, str, sizeof(wchar_t), size,
                                     sizeof(wchar_t) == 2);
}


PyObject *
PyUnicode_FromStringAndSize(const char *u, Py_ssize_t size)
{
    if (size < 0) {
        PyErr_SetString(PyExc_SystemError,
                        "Negative size passed to PyUnicode_FromStringAndSize");
        return NULL;
    }
    if (u != NULL) {
        return PyUnicode_DecodeUTF8Stateful(u, size, NULL, NULL);
    }
    if (size > 0) {
        PyErr_SetString(PyExc_SystemError,
            "NULL string with positive size with NULL passed to PyUnicode_FromStringAndSize");
        return NULL;
    }
    return _PyUnicode_GetEmpty();
}

PyObject *
PyUnicode_FromString(const char *u)
{
    size_t size = strlen(u);
    if (size > PY_SSIZE_T_MAX) {
        PyErr_SetString(PyExc_OverflowError, "input too long");
        return NULL;
    }
    return PyUnicode_DecodeUTF8Stateful(u, (Py_ssize_t)size, NULL, NULL);
}


PyObject *
_PyUnicode_FromId(_Py_Identifier *id)
{
    PyMutex_Lock((PyMutex *)&id->mutex);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    struct _Py_unicode_ids *ids = &interp->unicode.ids;

    Py_ssize_t index = _Py_atomic_load_ssize(&id->index);
    if (index < 0) {
        struct _Py_unicode_runtime_ids *rt_ids = &interp->runtime->unicode_state.ids;

        PyMutex_Lock(&rt_ids->mutex);
        // Check again to detect concurrent access. Another thread can have
        // initialized the index while this thread waited for the lock.
        index = _Py_atomic_load_ssize(&id->index);
        if (index < 0) {
            assert(rt_ids->next_index < PY_SSIZE_T_MAX);
            index = rt_ids->next_index;
            rt_ids->next_index++;
            _Py_atomic_store_ssize(&id->index, index);
        }
        PyMutex_Unlock(&rt_ids->mutex);
    }
    assert(index >= 0);

    PyObject *obj;
    if (index < ids->size) {
        obj = ids->array[index];
        if (obj) {
            // Return a borrowed reference
            goto end;
        }
    }

    obj = PyUnicode_DecodeUTF8Stateful(id->string, strlen(id->string),
                                       NULL, NULL);
    if (!obj) {
        goto end;
    }
    _PyUnicode_InternImmortal(interp, &obj);

    if (index >= ids->size) {
        // Overallocate to reduce the number of realloc
        Py_ssize_t new_size = Py_MAX(index * 2, 16);
        Py_ssize_t item_size = sizeof(ids->array[0]);
        PyObject **new_array = PyMem_Realloc(ids->array, new_size * item_size);
        if (new_array == NULL) {
            PyErr_NoMemory();
            obj = NULL;
            goto end;
        }
        memset(&new_array[ids->size], 0, (new_size - ids->size) * item_size);
        ids->array = new_array;
        ids->size = new_size;
    }

    // The array stores a strong reference
    ids->array[index] = obj;

end:
    PyMutex_Unlock((PyMutex *)&id->mutex);
    // Return a borrowed reference
    return obj;
}


static void
unicode_clear_identifiers(struct _Py_unicode_state *state)
{
    struct _Py_unicode_ids *ids = &state->ids;
    for (Py_ssize_t i=0; i < ids->size; i++) {
        Py_XDECREF(ids->array[i]);
    }
    ids->size = 0;
    PyMem_Free(ids->array);
    ids->array = NULL;
    // Don't reset _PyRuntime next_index: _Py_Identifier.id remains valid
    // after Py_Finalize().
}

/* Return a new string with the given characters.  The result is a compact
   UTF-8 string, not an ASCII string, if minchar >= 128. */
static Py_NO_INLINE PyObject *
unicode_encode_fsr(int kind, const void *buffer, Py_ssize_t size,
                   Py_UCS4 minchar)
{
    Py_ssize_t bytes = size;
    Py_UCS4 maxchar = 0;
    int surrogates = 0;
#define SIZE_LOOP(TYPE, WIDE) \
    do { \
        const TYPE *in = (const TYPE *)buffer; \
        Py_ssize_t extra = 0, sur = 0; \
        Py_UCS4 m = 0; \
        for (Py_ssize_t i = 0; i < size; i++) { \
            Py_UCS4 ch = in[i]; \
            extra += (ch >= 0x80) + (WIDE && ch >= 0x800) \
                     + (WIDE && ch >= 0x10000); \
            sur += WIDE && (ch - 0xd800U) < 0x800U; \
            m = Py_MAX(m, ch); \
        } \
        bytes += extra; maxchar = m; surrogates = sur != 0; \
    } while (0)
    if (size > PY_SSIZE_T_MAX / 4) {
        return PyErr_NoMemory();
    }
    switch (kind) {
    case PyUnicode_1BYTE_KIND: SIZE_LOOP(Py_UCS1, 0); break;
    case PyUnicode_2BYTE_KIND: SIZE_LOOP(Py_UCS2, 1); break;
    default: SIZE_LOOP(Py_UCS4, 1); break;
    }
#undef SIZE_LOOP
    if (maxchar > MAX_UNICODE) {
        unicode_invalid_character(PyExc_SystemError, maxchar);
        return NULL;
    }
    char *data;
    PyObject *result = unicode_new_utf8(bytes, size, Py_MAX(maxchar, minchar),
                                        surrogates, &data);
    if (result == NULL) {
        return NULL;
    }
    unsigned char *out = (unsigned char *)data;
#define ENCODE_LOOP(TYPE) \
    do { \
        const TYPE *in = (const TYPE *)buffer; \
        for (Py_ssize_t i = 0; i < size; i++) { \
            out = _PyUnicode_WriteUTF8Char(out, in[i]); \
        } \
    } while (0)
    switch (kind) {
    case PyUnicode_1BYTE_KIND: ENCODE_LOOP(Py_UCS1); break;
    case PyUnicode_2BYTE_KIND: ENCODE_LOOP(Py_UCS2); break;
    default: ENCODE_LOOP(Py_UCS4); break;
    }
#undef ENCODE_LOOP
    assert(out == (unsigned char *)data + bytes);
    assert(_PyUnicode_CheckConsistency(result, 1));
    return result;
}


/* Internal function, doesn't check maximum character */

PyObject*
_PyUnicode_FromASCII(const char *buffer, Py_ssize_t size)
{
    const unsigned char *s = (const unsigned char *)buffer;
    PyObject *unicode;
    if (size == 1) {
#ifdef Py_DEBUG
        assert((unsigned char)s[0] < 128);
#endif
        return get_latin1_char(s[0]);
    }
    unicode = PyUnicode_New(size, 127);
    if (!unicode)
        return NULL;
    memcpy(PyUnicode_1BYTE_DATA(unicode), s, size);
    assert(_PyUnicode_CheckConsistency(unicode, 1));
    return unicode;
}

static Py_UCS4
kind_maxchar_limit(int kind)
{
    switch (kind) {
    case PyUnicode_1BYTE_KIND:
        return 0x80;
    case PyUnicode_2BYTE_KIND:
        return 0x100;
    case PyUnicode_4BYTE_KIND:
        return 0x10000;
    default:
        Py_UNREACHABLE();
    }
}

static PyObject*
_PyUnicode_FromUCS1(const Py_UCS1* u, Py_ssize_t size)
{
    unsigned char max_char;

    if (size == 0) {
        _Py_RETURN_UNICODE_EMPTY();
    }
    assert(size > 0);
    if (size == 1) {
        return get_latin1_char(u[0]);
    }

    max_char = ucs1lib_find_max_char(u, u + size);
    if (max_char < 128) {
        return _PyUnicode_FromASCII((const char *)u, size);
    }
    return unicode_encode_fsr(PyUnicode_1BYTE_KIND, u, size, 0);
}

static PyObject*
_PyUnicode_FromUCS2(const Py_UCS2 *u, Py_ssize_t size)
{
    if (size == 0)
        _Py_RETURN_UNICODE_EMPTY();
    assert(size > 0);
    if (size == 1)
        return unicode_char(u[0]);

    return unicode_encode_fsr(PyUnicode_2BYTE_KIND, u, size, 0);
}

static PyObject*
_PyUnicode_FromUCS4(const Py_UCS4 *u, Py_ssize_t size)
{
    if (size == 0)
        _Py_RETURN_UNICODE_EMPTY();
    assert(size > 0);

    if (size == 1) {
        // Raise SystemError if the character is invalid
        return unicode_char(u[0]);
    }

    return unicode_encode_fsr(PyUnicode_4BYTE_KIND, u, size, 0);
}

int
PyUnicodeWriter_WriteUCS4(PyUnicodeWriter *pub_writer,
                          const Py_UCS4 *str,
                          Py_ssize_t size)
{
    _PyUnicodeWriter *writer = (_PyUnicodeWriter*)pub_writer;

    if (size < 0) {
        PyErr_SetString(PyExc_ValueError,
                        "size must be positive");
        return -1;
    }

    if (size == 0) {
        return 0;
    }

    return unicode_writer_write_wide(writer, str, PyUnicode_4BYTE_KIND,
                                     size, 0);
}


PyObject*
PyUnicode_FromKindAndData(int kind, const void *buffer, Py_ssize_t size)
{
    if (size < 0) {
        PyErr_SetString(PyExc_ValueError, "size must be positive");
        return NULL;
    }
    switch (kind) {
    case PyUnicode_1BYTE_KIND:
        return _PyUnicode_FromUCS1(buffer, size);
    case PyUnicode_2BYTE_KIND:
        return _PyUnicode_FromUCS2(buffer, size);
    case PyUnicode_4BYTE_KIND:
        return _PyUnicode_FromUCS4(buffer, size);
    default:
        PyErr_SetString(PyExc_SystemError, "invalid kind");
        return NULL;
    }
}

PyObject*
_PyUnicode_Copy(PyObject *unicode)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    Py_ssize_t size;
    const char *utf8 = _PyUnicode_GetPrimaryUTF8(unicode, &size);
    if (utf8 != NULL) {
        return _PyUnicode_FromUTF8AndMetadata(
            utf8, size, PyUnicode_GET_LENGTH(unicode),
            PyUnicode_MAX_CHAR_VALUE(unicode),
            _PyASCIIObject_CAST(unicode)->state.has_surrogates);
    }
    return PyUnicode_FromKindAndData(PyUnicode_KIND(unicode),
                                     PyUnicode_DATA(unicode),
                                     PyUnicode_GET_LENGTH(unicode));
}


static Py_UCS4*
as_ucs4(PyObject *string, Py_UCS4 *target, Py_ssize_t targetsize,
        int copy_null)
{
    Py_ssize_t len, targetlen;
    len = PyUnicode_GET_LENGTH(string);
    targetlen = len;
    if (copy_null)
        targetlen++;
    if (!target) {
        target = PyMem_New(Py_UCS4, targetlen);
        if (!target) {
            PyErr_NoMemory();
            return NULL;
        }
    }
    else {
        if (targetsize < targetlen) {
            PyErr_Format(PyExc_SystemError,
                         "string is longer than the buffer");
            if (copy_null && 0 < targetsize)
                target[0] = 0;
            return NULL;
        }
    }
    unicode_scan reader;
    unicode_scan_init(&reader, string);
    for (Py_ssize_t i = 0; i < len; i++) {
        target[i] = unicode_scan_next(&reader, i);
    }
    if (copy_null)
        target[len] = 0;
    return target;
}

Py_UCS4*
PyUnicode_AsUCS4(PyObject *string, Py_UCS4 *target, Py_ssize_t targetsize,
                 int copy_null)
{
    if (target == NULL || targetsize < 0) {
        PyErr_BadInternalCall();
        return NULL;
    }
    return as_ucs4(string, target, targetsize, copy_null);
}

Py_UCS4*
PyUnicode_AsUCS4Copy(PyObject *string)
{
    return as_ucs4(string, NULL, 0, 1);
}

static int
unicode_fromformat_write_str(_PyUnicodeWriter *writer, PyObject *str,
                             Py_ssize_t width, Py_ssize_t precision, int flags)
{
    Py_ssize_t length, fill;

    length = PyUnicode_GET_LENGTH(str);
    if ((precision == -1 || precision >= length) && width <= length) {
        return _PyUnicodeWriter_WriteStr(writer, str);
    }

    if (precision != -1)
        length = Py_MIN(precision, length);

    fill = Py_MAX(width - length, 0);
    if (fill && !(flags & F_LJUST)) {
        if (_PyUnicodeWriter_WriteFill(writer, ' ', fill) == -1)
            return -1;
    }

    if (_PyUnicodeWriter_WriteSubstring(writer, str, 0, length) == -1) {
        return -1;
    }

    if (fill && (flags & F_LJUST)) {
        if (_PyUnicodeWriter_WriteFill(writer, ' ', fill) == -1)
            return -1;
    }

    return 0;
}

static int
unicode_fromformat_write_utf8(_PyUnicodeWriter *writer, const char *str,
                              Py_ssize_t width, Py_ssize_t precision, int flags)
{
    /* UTF-8 */
    Py_ssize_t *pconsumed = NULL;
    Py_ssize_t length;
    if (precision == -1) {
        length = strlen(str);
    }
    else {
        length = 0;
        while (length < precision && str[length]) {
            length++;
        }
        if (length == precision) {
            /* The input string is not NUL-terminated.  If it ends with an
             * incomplete UTF-8 sequence, truncate the string just before it.
             * Incomplete sequences in the middle and sequences which cannot
             * be valid prefixes are still treated as errors and replaced
             * with \xfffd. */
            pconsumed = &length;
        }
    }

    if (width < 0) {
        return _PyUnicode_DecodeUTF8Writer(writer, str, length,
                                           _Py_ERROR_REPLACE, "replace", pconsumed);
    }

    PyObject *unicode = PyUnicode_DecodeUTF8Stateful(str, length,
                                                     "replace", pconsumed);
    if (unicode == NULL)
        return -1;

    int res = unicode_fromformat_write_str(writer, unicode,
                                           width, -1, flags);
    Py_DECREF(unicode);
    return res;
}

static int
unicode_fromformat_write_wcstr(_PyUnicodeWriter *writer, const wchar_t *str,
                              Py_ssize_t width, Py_ssize_t precision, int flags)
{
    Py_ssize_t length;
    if (precision == -1) {
        length = wcslen(str);
    }
    else {
        length = 0;
        while (length < precision && str[length]) {
            length++;
        }
    }

    if (width < 0) {
        return PyUnicodeWriter_WriteWideChar((PyUnicodeWriter*)writer,
                                             str, length);
    }

    PyObject *unicode = PyUnicode_FromWideChar(str, length);
    if (unicode == NULL)
        return -1;

    int res = unicode_fromformat_write_str(writer, unicode, width, -1, flags);
    Py_DECREF(unicode);
    return res;
}

#define F_LONG 1
#define F_LONGLONG 2
#define F_SIZE 3
#define F_PTRDIFF 4
#define F_INTMAX 5

static const char*
unicode_fromformat_arg(_PyUnicodeWriter *writer,
                       const char *f, va_list *vargs)
{
    const char *p;
    Py_ssize_t len;
    int flags = 0;
    Py_ssize_t width;
    Py_ssize_t precision;

    p = f;
    f++;
    if (*f == '%') {
        if (_PyUnicodeWriter_WriteCharInline(writer, '%') < 0)
            return NULL;
        f++;
        return f;
    }

    /* Parse flags. Example: "%-i" => flags=F_LJUST. */
    /* Flags '+', ' ' and '#' are not particularly useful.
     * They are not worth the implementation and maintenance costs.
     * In addition, '#' should add "0" for "o" conversions for compatibility
     * with printf, but it would confuse Python users. */
    while (1) {
        switch (*f++) {
        case '-': flags |= F_LJUST; continue;
        case '0': flags |= F_ZERO; continue;
        case '#': flags |= F_ALT; continue;
        }
        f--;
        break;
    }

    /* parse the width.precision part, e.g. "%2.5s" => width=2, precision=5 */
    width = -1;
    if (*f == '*') {
        width = va_arg(*vargs, int);
        if (width < 0) {
            flags |= F_LJUST;
            width = -width;
        }
        f++;
    }
    else if (Py_ISDIGIT((unsigned)*f)) {
        width = *f - '0';
        f++;
        while (Py_ISDIGIT((unsigned)*f)) {
            if (width > (PY_SSIZE_T_MAX - ((int)*f - '0')) / 10) {
                PyErr_SetString(PyExc_ValueError,
                                "width too big");
                return NULL;
            }
            width = (width * 10) + (*f - '0');
            f++;
        }
    }
    precision = -1;
    if (*f == '.') {
        f++;
        if (*f == '*') {
            precision = va_arg(*vargs, int);
            if (precision < 0) {
                precision = -2;
            }
            f++;
        }
        else if (Py_ISDIGIT((unsigned)*f)) {
            precision = (*f - '0');
            f++;
            while (Py_ISDIGIT((unsigned)*f)) {
                if (precision > (PY_SSIZE_T_MAX - ((int)*f - '0')) / 10) {
                    PyErr_SetString(PyExc_ValueError,
                                    "precision too big");
                    return NULL;
                }
                precision = (precision * 10) + (*f - '0');
                f++;
            }
        }
    }

    int sizemod = 0;
    if (*f == 'l') {
        if (f[1] == 'l') {
            sizemod = F_LONGLONG;
            f += 2;
        }
        else {
            sizemod = F_LONG;
            ++f;
        }
    }
    else if (*f == 'z') {
        sizemod = F_SIZE;
        ++f;
    }
    else if (*f == 't') {
        sizemod = F_PTRDIFF;
        ++f;
    }
    else if (*f == 'j') {
        sizemod = F_INTMAX;
        ++f;
    }
    if (f[0] != '\0' && f[1] == '\0')
        writer->overallocate = 0;

    switch (*f) {
    case 'd': case 'i': case 'o': case 'u': case 'x': case 'X':
        break;
    case 'c': case 'p':
        if (sizemod || width >= 0 || precision >= 0) goto invalid_format;
        break;
    case 's':
    case 'V':
        if (sizemod && sizemod != F_LONG) goto invalid_format;
        break;
    default:
        if (sizemod) goto invalid_format;
        break;
    }

    switch (*f) {
    case 'c':
    {
        int ordinal = va_arg(*vargs, int);
        if (ordinal < 0 || ordinal > MAX_UNICODE) {
            PyErr_SetString(PyExc_OverflowError,
                            "character argument not in range(0x110000)");
            return NULL;
        }
        if (_PyUnicodeWriter_WriteCharInline(writer, ordinal) < 0)
            return NULL;
        break;
    }

    case 'd': case 'i':
    case 'o': case 'u': case 'x': case 'X':
    {
        char buffer[_Py_MAX_INTMAX_CHARS];

        // Fill buffer using sprinf, with one of many possible format
        // strings, like "%llX" for `long long` in hexadecimal.
        // The type/size is in `sizemod`; the format is in `*f`.

        // Use macros with nested switches to keep the sprintf format strings
        // as compile-time literals, avoiding warnings and maybe allowing
        // optimizations.

        // `SPRINT` macro does one sprintf
        // Example usage: SPRINT("l", "X", unsigned long) expands to
        // sprintf(buffer, "%" "l" "X", va_arg(*vargs, unsigned long))
        #define SPRINT(SIZE_SPEC, FMT_CHAR, TYPE) \
            sprintf(buffer, "%" SIZE_SPEC FMT_CHAR, va_arg(*vargs, TYPE))

        // One inner switch to handle all format variants
        #define DO_SPRINTS(SIZE_SPEC, SIGNED_TYPE, UNSIGNED_TYPE)             \
            switch (*f) {                                                     \
                case 'o': len = SPRINT(SIZE_SPEC, "o", UNSIGNED_TYPE); break; \
                case 'u': len = SPRINT(SIZE_SPEC, "u", UNSIGNED_TYPE); break; \
                case 'x': len = SPRINT(SIZE_SPEC, "x", UNSIGNED_TYPE); break; \
                case 'X': len = SPRINT(SIZE_SPEC, "X", UNSIGNED_TYPE); break; \
                default:  len = SPRINT(SIZE_SPEC, "d", SIGNED_TYPE); break;   \
            }

        // Outer switch to handle all the sizes/types
        switch (sizemod) {
            case F_LONG:     DO_SPRINTS("l", long, unsigned long); break;
            case F_LONGLONG: DO_SPRINTS("ll", long long, unsigned long long); break;
            case F_SIZE:     DO_SPRINTS("z", Py_ssize_t, size_t); break;
            case F_PTRDIFF:  DO_SPRINTS("t", ptrdiff_t, ptrdiff_t); break;
            case F_INTMAX:   DO_SPRINTS("j", intmax_t, uintmax_t); break;
            default:         DO_SPRINTS("", int, unsigned int); break;
        }
        #undef SPRINT
        #undef DO_SPRINTS

        assert(len >= 1);

        int sign = (buffer[0] == '-');
        len -= sign;

        precision = Py_MAX(precision, len);
        width = Py_MAX(width, precision + sign);
        if ((flags & F_ZERO) && !(flags & F_LJUST)) {
            precision = width - sign;
        }

        Py_ssize_t spacepad = Py_MAX(width - precision - sign, 0);
        Py_ssize_t zeropad = Py_MAX(precision - len, 0);

        if (_PyUnicodeWriter_PrepareUTF8(writer, width) == -1) {
            return NULL;
        }
        if (spacepad && !(flags & F_LJUST)) {
            if (_PyUnicodeWriter_WriteFill(writer, ' ', spacepad) == -1)
                return NULL;
        }

        if (sign) {
            if (_PyUnicodeWriter_WriteChar(writer, '-') == -1)
                return NULL;
        }

        if (zeropad) {
            if (_PyUnicodeWriter_WriteFill(writer, '0', zeropad) == -1)
                return NULL;
        }

        if (_PyUnicodeWriter_WriteASCIIString(writer, &buffer[sign], len) < 0)
            return NULL;

        if (spacepad && (flags & F_LJUST)) {
            if (_PyUnicodeWriter_WriteFill(writer, ' ', spacepad) == -1)
                return NULL;
        }
        break;
    }

    case 'p':
    {
        char number[_Py_MAX_INTMAX_CHARS];

        len = sprintf(number, "%p", va_arg(*vargs, void*));
        assert(len >= 0);

        /* %p is ill-defined:  ensure leading 0x. */
        if (number[1] == 'X')
            number[1] = 'x';
        else if (number[1] != 'x') {
            memmove(number + 2, number,
                    strlen(number) + 1);
            number[0] = '0';
            number[1] = 'x';
            len += 2;
        }

        if (_PyUnicodeWriter_WriteASCIIString(writer, number, len) < 0)
            return NULL;
        break;
    }

    case 's':
    {
        if (sizemod) {
            const wchar_t *s = va_arg(*vargs, const wchar_t*);
            if (unicode_fromformat_write_wcstr(writer, s, width, precision, flags) < 0)
                return NULL;
        }
        else {
            /* UTF-8 */
            const char *s = va_arg(*vargs, const char*);
            if (unicode_fromformat_write_utf8(writer, s, width, precision, flags) < 0)
                return NULL;
        }
        break;
    }

    case 'U':
    {
        PyObject *obj = va_arg(*vargs, PyObject *);
        assert(obj && _PyUnicode_CHECK(obj));

        if (unicode_fromformat_write_str(writer, obj, width, precision, flags) == -1)
            return NULL;
        break;
    }

    case 'V':
    {
        PyObject *obj = va_arg(*vargs, PyObject *);
        const char *str;
        const wchar_t *wstr;
        if (sizemod) {
            wstr = va_arg(*vargs, const wchar_t*);
        }
        else {
            str = va_arg(*vargs, const char *);
        }
        if (obj) {
            assert(_PyUnicode_CHECK(obj));
            if (unicode_fromformat_write_str(writer, obj, width, precision, flags) == -1)
                return NULL;
        }
        else if (sizemod) {
            assert(wstr != NULL);
            if (unicode_fromformat_write_wcstr(writer, wstr, width, precision, flags) < 0)
                return NULL;
        }
        else {
            assert(str != NULL);
            if (unicode_fromformat_write_utf8(writer, str, width, precision, flags) < 0)
                return NULL;
        }
        break;
    }

    case 'S':
    {
        PyObject *obj = va_arg(*vargs, PyObject *);
        PyObject *str;
        assert(obj);
        str = PyObject_Str(obj);
        if (!str)
            return NULL;
        if (unicode_fromformat_write_str(writer, str, width, precision, flags) == -1) {
            Py_DECREF(str);
            return NULL;
        }
        Py_DECREF(str);
        break;
    }

    case 'R':
    {
        PyObject *obj = va_arg(*vargs, PyObject *);
        PyObject *repr;
        assert(obj);
        repr = PyObject_Repr(obj);
        if (!repr)
            return NULL;
        if (unicode_fromformat_write_str(writer, repr, width, precision, flags) == -1) {
            Py_DECREF(repr);
            return NULL;
        }
        Py_DECREF(repr);
        break;
    }

    case 'A':
    {
        PyObject *obj = va_arg(*vargs, PyObject *);
        PyObject *ascii;
        assert(obj);
        ascii = PyObject_ASCII(obj);
        if (!ascii)
            return NULL;
        if (unicode_fromformat_write_str(writer, ascii, width, precision, flags) == -1) {
            Py_DECREF(ascii);
            return NULL;
        }
        Py_DECREF(ascii);
        break;
    }

    case 'T':
    {
        PyObject *obj = va_arg(*vargs, PyObject *);
        PyTypeObject *type = (PyTypeObject *)Py_NewRef(Py_TYPE(obj));

        PyObject *type_name;
        if (flags & F_ALT) {
            type_name = _PyType_GetFullyQualifiedName(type, ':');
        }
        else {
            type_name = PyType_GetFullyQualifiedName(type);
        }
        Py_DECREF(type);
        if (!type_name) {
            return NULL;
        }

        if (unicode_fromformat_write_str(writer, type_name,
                                         width, precision, flags) == -1) {
            Py_DECREF(type_name);
            return NULL;
        }
        Py_DECREF(type_name);
        break;
    }

    case 'N':
    {
        PyObject *type_raw = va_arg(*vargs, PyObject *);
        assert(type_raw != NULL);

        if (!PyType_Check(type_raw)) {
            PyErr_SetString(PyExc_TypeError, "%N argument must be a type");
            return NULL;
        }
        PyTypeObject *type = (PyTypeObject*)type_raw;

        PyObject *type_name;
        if (flags & F_ALT) {
            type_name = _PyType_GetFullyQualifiedName(type, ':');
        }
        else {
            type_name = PyType_GetFullyQualifiedName(type);
        }
        if (!type_name) {
            return NULL;
        }
        if (unicode_fromformat_write_str(writer, type_name,
                                         width, precision, flags) == -1) {
            Py_DECREF(type_name);
            return NULL;
        }
        Py_DECREF(type_name);
        break;
    }

    default:
    invalid_format:
        PyErr_Format(PyExc_SystemError, "invalid format string: %s", p);
        return NULL;
    }

    f++;
    return f;
}

static int
unicode_from_format(_PyUnicodeWriter *writer, const char *format, va_list vargs)
{
    Py_ssize_t len = strlen(format);
    writer->min_length += len + 100;
    writer->overallocate = 1;

    // Copy varags to be able to pass a reference to a subfunction.
    va_list vargs2;
    va_copy(vargs2, vargs);

    // _PyUnicodeWriter_WriteASCIIString() below requires the format string
    // to be encoded to ASCII.
    int is_ascii = (ucs1lib_find_max_char((Py_UCS1*)format, (Py_UCS1*)format + len) < 128);
    if (!is_ascii) {
        Py_ssize_t i;
        for (i=0; i < len && (unsigned char)format[i] <= 127; i++);
        PyErr_Format(PyExc_ValueError,
            "PyUnicode_FromFormatV() expects an ASCII-encoded format "
            "string, got a non-ASCII byte: 0x%02x",
            (unsigned char)format[i]);
        goto fail;
    }

    for (const char *f = format; *f; ) {
        if (*f == '%') {
            f = unicode_fromformat_arg(writer, f, &vargs2);
            if (f == NULL)
                goto fail;
        }
        else {
            const char *p = strchr(f, '%');
            if (p != NULL) {
                len = p - f;
            }
            else {
                len = strlen(f);
                writer->overallocate = 0;
            }

            if (_PyUnicodeWriter_WriteASCIIString(writer, f, len) < 0) {
                goto fail;
            }
            f += len;
        }
    }
    va_end(vargs2);
    return 0;

  fail:
    va_end(vargs2);
    return -1;
}

PyObject *
PyUnicode_FromFormatV(const char *format, va_list vargs)
{
    _PyUnicodeWriter writer;
    _PyUnicodeWriter_Init(&writer);

    if (unicode_from_format(&writer, format, vargs) < 0) {
        _PyUnicodeWriter_Dealloc(&writer);
        return NULL;
    }
    return _PyUnicodeWriter_Finish(&writer);
}

PyObject *
PyUnicode_FromFormat(const char *format, ...)
{
    PyObject* ret;
    va_list vargs;

    va_start(vargs, format);
    ret = PyUnicode_FromFormatV(format, vargs);
    va_end(vargs);
    return ret;
}

int
PyUnicodeWriter_Format(PyUnicodeWriter *writer, const char *format, ...)
{
    va_list vargs;
    va_start(vargs, format);
    int res = _PyUnicodeWriter_FormatV(writer, format, vargs);
    va_end(vargs);
    return res;
}

int
_PyUnicodeWriter_FormatV(PyUnicodeWriter *pub_writer, const char *format,
                         va_list vargs)
{
    _PyUnicodeWriter *writer = (_PyUnicodeWriter*)pub_writer;
    Py_ssize_t old_pos = writer->pos;

    int res = unicode_from_format(writer, format, vargs);

    if (res < 0) {
        _PyUnicodeWriter_Truncate(writer, old_pos);
    }
    return res;
}

static Py_ssize_t
unicode_get_widechar_size(PyObject *unicode)
{
    Py_ssize_t res;

    assert(unicode != NULL);
    assert(_PyUnicode_CHECK(unicode));

    res = _PyUnicode_LENGTH(unicode);
#if SIZEOF_WCHAR_T == 2
    if (PyUnicode_KIND(unicode) == PyUnicode_4BYTE_KIND) {
        Py_ssize_t cursor = 0;
        Py_UCS4 ch;
        while (_PyUnicode_Next(unicode, &cursor, &ch)) {
            res += ch > 0xffff;
        }
    }
#endif
    return res;
}

static void
unicode_copy_as_widechar(PyObject *unicode, wchar_t *w, Py_ssize_t size)
{
    assert(unicode != NULL);
    assert(_PyUnicode_CHECK(unicode));

    unicode_scan reader;
    unicode_scan_init(&reader, unicode);
    if (reader.data != NULL && reader.kind == sizeof(wchar_t)) {
        memcpy(w, reader.data, size * sizeof(wchar_t));
        return;
    }

    Py_ssize_t index = 0;
    for (Py_ssize_t i = 0; i < size; i++) {
        Py_UCS4 ch = unicode_scan_next(&reader, index++);
#if SIZEOF_WCHAR_T == 2
        if (ch > 0xffff) {
            w[i++] = Py_UNICODE_HIGH_SURROGATE(ch);
            if (i == size) {
                break;
            }
            ch = Py_UNICODE_LOW_SURROGATE(ch);
        }
#endif
        w[i] = (wchar_t)ch;
    }
}

#ifdef HAVE_WCHAR_H

/* Convert a Unicode object to a wide character string.

   - If w is NULL: return the number of wide characters (including the null
     character) required to convert the unicode object. Ignore size argument.

   - Otherwise: return the number of wide characters (excluding the null
     character) written into w. Write at most size wide characters (including
     the null character). */
Py_ssize_t
PyUnicode_AsWideChar(PyObject *unicode,
                     wchar_t *w,
                     Py_ssize_t size)
{
    Py_ssize_t res;

    if (unicode == NULL) {
        PyErr_BadInternalCall();
        return -1;
    }
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return -1;
    }

    res = unicode_get_widechar_size(unicode);
    if (w == NULL) {
        return res + 1;
    }

    if (size > res) {
        size = res + 1;
    }
    else {
        res = size;
    }
    unicode_copy_as_widechar(unicode, w, size);

#ifdef HAVE_NON_UNICODE_WCHAR_T_REPRESENTATION
    /* Oracle Solaris uses non-Unicode internal wchar_t form for
       non-Unicode locales and hence needs conversion first. */
    if (_Py_LocaleUsesNonUnicodeWchar()) {
        if (_Py_EncodeNonUnicodeWchar_InPlace(w, size) < 0) {
            return -1;
        }
    }
#endif

    return res;
}

wchar_t*
PyUnicode_AsWideCharString(PyObject *unicode,
                           Py_ssize_t *size)
{
    wchar_t *buffer;
    Py_ssize_t buflen;

    if (unicode == NULL) {
        PyErr_BadInternalCall();
        return NULL;
    }
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }

    buflen = unicode_get_widechar_size(unicode);
    buffer = (wchar_t *) PyMem_New(wchar_t, (buflen + 1));
    if (buffer == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    unicode_copy_as_widechar(unicode, buffer, buflen + 1);

#ifdef HAVE_NON_UNICODE_WCHAR_T_REPRESENTATION
    /* Oracle Solaris uses non-Unicode internal wchar_t form for
       non-Unicode locales and hence needs conversion first. */
    if (_Py_LocaleUsesNonUnicodeWchar()) {
        if (_Py_EncodeNonUnicodeWchar_InPlace(buffer, (buflen + 1)) < 0) {
            return NULL;
        }
    }
#endif

    if (size != NULL) {
        *size = buflen;
    }
    else if (wcslen(buffer) != (size_t)buflen) {
        PyMem_Free(buffer);
        PyErr_SetString(PyExc_ValueError,
                        "embedded null character");
        return NULL;
    }
    return buffer;
}

#endif /* HAVE_WCHAR_H */

int
_PyUnicode_WideCharString_Converter(PyObject *obj, void *ptr)
{
    wchar_t **p = (wchar_t **)ptr;
    if (obj == NULL) {
        PyMem_Free(*p);
        *p = NULL;
        return 1;
    }
    if (PyUnicode_Check(obj)) {
        *p = PyUnicode_AsWideCharString(obj, NULL);
        if (*p == NULL) {
            return 0;
        }
        return Py_CLEANUP_SUPPORTED;
    }
    PyErr_Format(PyExc_TypeError,
                 "argument must be str, not %.50s",
                 Py_TYPE(obj)->tp_name);
    return 0;
}

int
_PyUnicode_WideCharString_Opt_Converter(PyObject *obj, void *ptr)
{
    wchar_t **p = (wchar_t **)ptr;
    if (obj == NULL) {
        PyMem_Free(*p);
        *p = NULL;
        return 1;
    }
    if (obj == Py_None) {
        *p = NULL;
        return 1;
    }
    if (PyUnicode_Check(obj)) {
        *p = PyUnicode_AsWideCharString(obj, NULL);
        if (*p == NULL) {
            return 0;
        }
        return Py_CLEANUP_SUPPORTED;
    }
    PyErr_Format(PyExc_TypeError,
                 "argument must be str or None, not %.50s",
                 Py_TYPE(obj)->tp_name);
    return 0;
}

PyObject *
PyUnicode_FromOrdinal(int ordinal)
{
    if (ordinal < 0 || ordinal > MAX_UNICODE) {
        PyErr_SetString(PyExc_ValueError,
                        "chr() arg not in range(0x110000)");
        return NULL;
    }

    return unicode_char((Py_UCS4)ordinal);
}

PyObject *
PyUnicode_FromObject(PyObject *obj)
{
    /* XXX Perhaps we should make this API an alias of
       PyObject_Str() instead ?! */
    if (PyUnicode_CheckExact(obj)) {
        return Py_NewRef(obj);
    }
    if (PyUnicode_Check(obj)) {
        /* For a Unicode subtype that's not a Unicode object,
           return a true Unicode object with the same data. */
        return _PyUnicode_Copy(obj);
    }
    PyErr_Format(PyExc_TypeError,
                 "Can't convert '%.100s' object to str implicitly",
                 Py_TYPE(obj)->tp_name);
    return NULL;
}

PyObject *
PyUnicode_FromEncodedObject(PyObject *obj,
                            const char *encoding,
                            const char *errors)
{
    Py_buffer buffer;
    PyObject *v;

    if (obj == NULL) {
        PyErr_BadInternalCall();
        return NULL;
    }

    /* Decoding bytes objects is the most common case and should be fast */
    if (PyBytes_Check(obj)) {
        if (PyBytes_GET_SIZE(obj) == 0) {
            if (unicode_check_encoding_errors(encoding, errors) < 0) {
                return NULL;
            }
            _Py_RETURN_UNICODE_EMPTY();
        }
        return PyUnicode_Decode(
                PyBytes_AS_STRING(obj), PyBytes_GET_SIZE(obj),
                encoding, errors);
    }

    if (PyUnicode_Check(obj)) {
        PyErr_SetString(PyExc_TypeError,
                        "decoding str is not supported");
        return NULL;
    }

    /* Retrieve a bytes buffer view through the PEP 3118 buffer interface */
    if (PyObject_GetBuffer(obj, &buffer, PyBUF_SIMPLE) < 0) {
        PyErr_Format(PyExc_TypeError,
                     "decoding to str: need a bytes-like object, %.80s found",
                     Py_TYPE(obj)->tp_name);
        return NULL;
    }

    if (buffer.len == 0) {
        PyBuffer_Release(&buffer);
        if (unicode_check_encoding_errors(encoding, errors) < 0) {
            return NULL;
        }
        _Py_RETURN_UNICODE_EMPTY();
    }

    v = PyUnicode_Decode((char*) buffer.buf, buffer.len, encoding, errors);
    PyBuffer_Release(&buffer);
    return v;
}

/* Normalize an encoding name like encodings.normalize_encoding()
   but allow to convert to lowercase if *to_lower* is true.
   Return 1 on success, or 0 on error (encoding is longer than lower_len-1). */
int
_Py_normalize_encoding(const char *encoding,
                       char *lower,
                       size_t lower_len,
                       int to_lower)
{
    const char *e;
    char *l;
    char *l_end;
    int punct;

    assert(encoding != NULL);

    e = encoding;
    l = lower;
    l_end = &lower[lower_len - 1];
    punct = 0;
    while (1) {
        char c = *e;
        if (c == 0) {
            break;
        }

        if (Py_ISALNUM(c) || c == '.') {
            if (punct && l != lower) {
                if (l == l_end) {
                    return 0;
                }
                *l++ = '_';
            }
            punct = 0;

            if (l == l_end) {
                return 0;
            }
            *l++ = to_lower ? Py_TOLOWER(c) : c;
        }
        else {
            punct = 1;
        }

        e++;
    }
    *l = '\0';
    return 1;
}

PyObject *
PyUnicode_Decode(const char *s,
                 Py_ssize_t size,
                 const char *encoding,
                 const char *errors)
{
    PyObject *buffer = NULL, *unicode;
    Py_buffer info;
    char buflower[11];   /* strlen("iso-8859-1\0") == 11, longest shortcut */

    if (unicode_check_encoding_errors(encoding, errors) < 0) {
        return NULL;
    }

    if (size == 0) {
        _Py_RETURN_UNICODE_EMPTY();
    }

    if (encoding == NULL) {
        return PyUnicode_DecodeUTF8Stateful(s, size, errors, NULL);
    }

    /* Shortcuts for common default encodings */
    if (_Py_normalize_encoding(encoding, buflower, sizeof(buflower), 1)) {
        char *lower = buflower;

        /* Fast paths */
        if (lower[0] == 'u' && lower[1] == 't' && lower[2] == 'f') {
            lower += 3;
            if (*lower == '_') {
                /* Match "utf8" and "utf_8" */
                lower++;
            }

            if (lower[0] == '8' && lower[1] == 0) {
                return PyUnicode_DecodeUTF8Stateful(s, size, errors, NULL);
            }
            else if (lower[0] == '1' && lower[1] == '6' && lower[2] == 0) {
                return PyUnicode_DecodeUTF16(s, size, errors, 0);
            }
            else if (lower[0] == '3' && lower[1] == '2' && lower[2] == 0) {
                return PyUnicode_DecodeUTF32(s, size, errors, 0);
            }
        }
        else {
            if (strcmp(lower, "ascii") == 0
                || strcmp(lower, "us_ascii") == 0) {
                return PyUnicode_DecodeASCII(s, size, errors);
            }
    #ifdef MS_WINDOWS
            else if (strcmp(lower, "mbcs") == 0) {
                return PyUnicode_DecodeMBCS(s, size, errors);
            }
    #endif
            else if (strcmp(lower, "latin1") == 0
                     || strcmp(lower, "latin_1") == 0
                     || strcmp(lower, "iso_8859_1") == 0
                     || strcmp(lower, "iso8859_1") == 0) {
                return PyUnicode_DecodeLatin1(s, size, errors);
            }
        }
    }

    /* Decode via the codec registry */
    buffer = NULL;
    if (PyBuffer_FillInfo(&info, NULL, (void *)s, size, 1, PyBUF_FULL_RO) < 0)
        goto onError;
    buffer = PyMemoryView_FromBuffer(&info);
    if (buffer == NULL)
        goto onError;
    unicode = _PyCodec_DecodeText(buffer, encoding, errors);
    if (unicode == NULL)
        goto onError;
    if (!PyUnicode_Check(unicode)) {
        PyErr_Format(PyExc_TypeError,
                     "'%.400s' decoder returned '%.400s' instead of 'str'; "
                     "use codecs.decode() to decode to arbitrary types",
                     encoding,
                     Py_TYPE(unicode)->tp_name);
        Py_DECREF(unicode);
        goto onError;
    }
    Py_DECREF(buffer);
    return unicode_result(unicode);

  onError:
    Py_XDECREF(buffer);
    return NULL;
}

PyAPI_FUNC(PyObject *)
PyUnicode_AsDecodedObject(PyObject *unicode,
                          const char *encoding,
                          const char *errors)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }

    if (encoding == NULL)
        encoding = PyUnicode_GetDefaultEncoding();

    /* Decode via the codec registry */
    return PyCodec_Decode(unicode, encoding, errors);
}

PyAPI_FUNC(PyObject *)
PyUnicode_AsDecodedUnicode(PyObject *unicode,
                           const char *encoding,
                           const char *errors)
{
    PyObject *v;

    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        goto onError;
    }

    if (encoding == NULL)
        encoding = PyUnicode_GetDefaultEncoding();

    /* Decode via the codec registry */
    v = PyCodec_Decode(unicode, encoding, errors);
    if (v == NULL)
        goto onError;
    if (!PyUnicode_Check(v)) {
        PyErr_Format(PyExc_TypeError,
                     "'%.400s' decoder returned '%.400s' instead of 'str'; "
                     "use codecs.decode() to decode to arbitrary types",
                     encoding,
                     Py_TYPE(unicode)->tp_name);
        Py_DECREF(v);
        goto onError;
    }
    return unicode_result(v);

  onError:
    return NULL;
}

PyAPI_FUNC(PyObject *)
PyUnicode_AsEncodedObject(PyObject *unicode,
                          const char *encoding,
                          const char *errors)
{
    PyObject *v;

    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        goto onError;
    }

    if (encoding == NULL)
        encoding = PyUnicode_GetDefaultEncoding();

    /* Encode via the codec registry */
    v = PyCodec_Encode(unicode, encoding, errors);
    if (v == NULL)
        goto onError;
    return v;

  onError:
    return NULL;
}


static PyObject *
unicode_encode_locale(PyObject *unicode, _Py_error_handler error_handler,
                      int current_locale)
{
    Py_ssize_t wlen;
    wchar_t *wstr = PyUnicode_AsWideCharString(unicode, &wlen);
    if (wstr == NULL) {
        return NULL;
    }

    if ((size_t)wlen != wcslen(wstr)) {
        PyErr_SetString(PyExc_ValueError, "embedded null character");
        PyMem_Free(wstr);
        return NULL;
    }

    char *str;
    size_t str_len;
    size_t error_pos;
    int res = _Py_EncodeLocale(wstr, &str, &str_len, &error_pos,
                               current_locale, error_handler);
    PyMem_Free(wstr);

    if (res != 0) {
        if (res == _Py_CODEC_ENCODE_ERROR) {
            PyObject *exc;
            assert(error_pos <= (size_t)(PY_SSIZE_T_MAX - 1));
            exc = PyObject_CallFunction(PyExc_UnicodeEncodeError, "sOnns",
                    "locale", unicode,
                    (Py_ssize_t)error_pos,
                    (Py_ssize_t)(error_pos+1),
                    "encode error");
            if (exc != NULL) {
                PyCodec_StrictErrors(exc);
                Py_DECREF(exc);
            }
        }
        else if (res == _Py_CODEC_UNSUPPORTED_ERROR_HANDLER) {
            PyErr_SetString(PyExc_ValueError, "unsupported error handler");
        }
        else {
            assert(res == _Py_CODEC_MEMORY_ERROR);
            PyErr_NoMemory();
        }
        return NULL;
    }

    PyObject *bytes = PyBytes_FromStringAndSize(str, str_len);
    PyMem_RawFree(str);
    return bytes;
}

PyObject *
PyUnicode_EncodeLocale(PyObject *unicode, const char *errors)
{
    _Py_error_handler error_handler = _Py_GetErrorHandler(errors);
    return unicode_encode_locale(unicode, error_handler, 1);
}

PyObject *
PyUnicode_EncodeFSDefault(PyObject *unicode)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    struct _Py_unicode_fs_codec *fs_codec = &interp->unicode.fs_codec;
    if (fs_codec->utf8) {
        return unicode_encode_utf8(unicode,
                                   fs_codec->error_handler,
                                   fs_codec->errors);
    }
#ifndef _Py_FORCE_UTF8_FS_ENCODING
    else if (fs_codec->encoding) {
        return PyUnicode_AsEncodedString(unicode,
                                         fs_codec->encoding,
                                         fs_codec->errors);
    }
#endif
    else {
        /* Before _PyUnicode_InitEncodings() is called, the Python codec
           machinery is not ready and so cannot be used:
           use wcstombs() in this case. */
        const PyConfig *config = _PyInterpreterState_GetConfig(interp);
        const wchar_t *filesystem_errors = config->filesystem_errors;
        assert(filesystem_errors != NULL);
        _Py_error_handler errors = get_error_handler_wide(filesystem_errors);
        assert(errors != _Py_ERROR_UNKNOWN);
#ifdef _Py_FORCE_UTF8_FS_ENCODING
        return unicode_encode_utf8(unicode, errors, NULL);
#else
        return unicode_encode_locale(unicode, errors, 0);
#endif
    }
}

PyObject *
PyUnicode_AsEncodedString(PyObject *unicode,
                          const char *encoding,
                          const char *errors)
{
    PyObject *v;
    char buflower[11];   /* strlen("iso_8859_1\0") == 11, longest shortcut */

    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }

    if (unicode_check_encoding_errors(encoding, errors) < 0) {
        return NULL;
    }

    if (encoding == NULL) {
        return _PyUnicode_AsUTF8String(unicode, errors);
    }

    /* Shortcuts for common default encodings */
    if (_Py_normalize_encoding(encoding, buflower, sizeof(buflower), 1)) {
        char *lower = buflower;

        /* Fast paths */
        if (lower[0] == 'u' && lower[1] == 't' && lower[2] == 'f') {
            lower += 3;
            if (*lower == '_') {
                /* Match "utf8" and "utf_8" */
                lower++;
            }

            if (lower[0] == '8' && lower[1] == 0) {
                return _PyUnicode_AsUTF8String(unicode, errors);
            }
            else if (lower[0] == '1' && lower[1] == '6' && lower[2] == 0) {
                return _PyUnicode_EncodeUTF16(unicode, errors, 0);
            }
            else if (lower[0] == '3' && lower[1] == '2' && lower[2] == 0) {
                return _PyUnicode_EncodeUTF32(unicode, errors, 0);
            }
        }
        else {
            if (strcmp(lower, "ascii") == 0
                || strcmp(lower, "us_ascii") == 0) {
                return _PyUnicode_AsASCIIString(unicode, errors);
            }
#ifdef MS_WINDOWS
            else if (strcmp(lower, "mbcs") == 0) {
                return PyUnicode_EncodeCodePage(CP_ACP, unicode, errors);
            }
#endif
            else if (strcmp(lower, "latin1") == 0 ||
                     strcmp(lower, "latin_1") == 0 ||
                     strcmp(lower, "iso_8859_1") == 0 ||
                     strcmp(lower, "iso8859_1") == 0) {
                return _PyUnicode_AsLatin1String(unicode, errors);
            }
        }
    }

    /* Encode via the codec registry */
    v = _PyCodec_EncodeText(unicode, encoding, errors);
    if (v == NULL)
        return NULL;

    /* The normal path */
    if (PyBytes_Check(v))
        return v;

    /* If the codec returns a buffer, raise a warning and convert to bytes */
    if (PyByteArray_Check(v)) {
        int error;
        PyObject *b;

        error = PyErr_WarnFormat(PyExc_RuntimeWarning, 1,
            "encoder %s returned bytearray instead of bytes; "
            "use codecs.encode() to encode to arbitrary types",
            encoding);
        if (error) {
            Py_DECREF(v);
            return NULL;
        }

        b = PyBytes_FromStringAndSize(PyByteArray_AS_STRING(v),
                                      PyByteArray_GET_SIZE(v));
        Py_DECREF(v);
        return b;
    }

    PyErr_Format(PyExc_TypeError,
                 "'%.400s' encoder returned '%.400s' instead of 'bytes'; "
                 "use codecs.encode() to encode to arbitrary types",
                 encoding,
                 Py_TYPE(v)->tp_name);
    Py_DECREF(v);
    return NULL;
}

PyAPI_FUNC(PyObject *)
PyUnicode_AsEncodedUnicode(PyObject *unicode,
                           const char *encoding,
                           const char *errors)
{
    PyObject *v;

    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        goto onError;
    }

    if (encoding == NULL)
        encoding = PyUnicode_GetDefaultEncoding();

    /* Encode via the codec registry */
    v = PyCodec_Encode(unicode, encoding, errors);
    if (v == NULL)
        goto onError;
    if (!PyUnicode_Check(v)) {
        PyErr_Format(PyExc_TypeError,
                     "'%.400s' encoder returned '%.400s' instead of 'str'; "
                     "use codecs.encode() to encode to arbitrary types",
                     encoding,
                     Py_TYPE(v)->tp_name);
        Py_DECREF(v);
        goto onError;
    }
    return v;

  onError:
    return NULL;
}

static PyObject*
unicode_decode_locale(const char *str, Py_ssize_t len,
                      _Py_error_handler errors, int current_locale)
{
    if (str[len] != '\0' || (size_t)len != strlen(str))  {
        PyErr_SetString(PyExc_ValueError, "embedded null byte");
        return NULL;
    }

    wchar_t *wstr;
    size_t wlen;
    int res = _Py_DecodeLocale(str, &wstr, &wlen, current_locale, errors);
    if (res != 0) {
        if (res == _Py_CODEC_DECODE_ERROR) {
            PyObject *exc;
            assert(wlen <= (size_t)(PY_SSIZE_T_MAX - 1));
            exc = PyObject_CallFunction(PyExc_UnicodeDecodeError, "sy#nns",
                                        "locale", str, len,
                                        (Py_ssize_t)wlen,
                                        (Py_ssize_t)(wlen + 1),
                                        "decode error");
            if (exc != NULL) {
                PyCodec_StrictErrors(exc);
                Py_DECREF(exc);
            }
        }
        else if (res == _Py_CODEC_UNSUPPORTED_ERROR_HANDLER) {
            PyErr_SetString(PyExc_ValueError, "unsupported error handler");
        }
        else {
            assert(res == _Py_CODEC_MEMORY_ERROR);
            PyErr_NoMemory();
        }
        return NULL;
    }

    PyObject *unicode = PyUnicode_FromWideChar(wstr, wlen);
    PyMem_RawFree(wstr);
    return unicode;
}

PyObject*
PyUnicode_DecodeLocaleAndSize(const char *str, Py_ssize_t len,
                              const char *errors)
{
    _Py_error_handler error_handler = _Py_GetErrorHandler(errors);
    return unicode_decode_locale(str, len, error_handler, 1);
}

PyObject*
PyUnicode_DecodeLocale(const char *str, const char *errors)
{
    Py_ssize_t size = (Py_ssize_t)strlen(str);
    _Py_error_handler error_handler = _Py_GetErrorHandler(errors);
    return unicode_decode_locale(str, size, error_handler, 1);
}


PyObject*
PyUnicode_DecodeFSDefault(const char *s) {
    Py_ssize_t size = (Py_ssize_t)strlen(s);
    return PyUnicode_DecodeFSDefaultAndSize(s, size);
}

PyObject*
PyUnicode_DecodeFSDefaultAndSize(const char *s, Py_ssize_t size)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    struct _Py_unicode_fs_codec *fs_codec = &interp->unicode.fs_codec;
    if (fs_codec->utf8) {
        return unicode_decode_utf8(s, size,
                                   fs_codec->error_handler,
                                   fs_codec->errors,
                                   NULL);
    }
#ifndef _Py_FORCE_UTF8_FS_ENCODING
    else if (fs_codec->encoding) {
        return PyUnicode_Decode(s, size,
                                fs_codec->encoding,
                                fs_codec->errors);
    }
#endif
    else {
        /* Before _PyUnicode_InitEncodings() is called, the Python codec
           machinery is not ready and so cannot be used:
           use mbstowcs() in this case. */
        const PyConfig *config = _PyInterpreterState_GetConfig(interp);
        const wchar_t *filesystem_errors = config->filesystem_errors;
        assert(filesystem_errors != NULL);
        _Py_error_handler errors = get_error_handler_wide(filesystem_errors);
        assert(errors != _Py_ERROR_UNKNOWN);
#ifdef _Py_FORCE_UTF8_FS_ENCODING
        return unicode_decode_utf8(s, size, errors, NULL, NULL);
#else
        return unicode_decode_locale(s, size, errors, 0);
#endif
    }
}


int
PyUnicode_FSConverter(PyObject* arg, void* addr)
{
    PyObject *path = NULL;
    PyObject *output = NULL;
    Py_ssize_t size;
    const char *data;
    if (arg == NULL) {
        Py_DECREF(*(PyObject**)addr);
        *(PyObject**)addr = NULL;
        return 1;
    }
    path = PyOS_FSPath(arg);
    if (path == NULL) {
        return 0;
    }
    if (PyBytes_Check(path)) {
        output = path;
    }
    else {  // PyOS_FSPath() guarantees its returned value is bytes or str.
        output = PyUnicode_EncodeFSDefault(path);
        Py_DECREF(path);
        if (!output) {
            return 0;
        }
        assert(PyBytes_Check(output));
    }

    size = PyBytes_GET_SIZE(output);
    data = PyBytes_AS_STRING(output);
    if ((size_t)size != strlen(data)) {
        PyErr_SetString(PyExc_ValueError, "embedded null byte");
        Py_DECREF(output);
        return 0;
    }
    *(PyObject**)addr = output;
    return Py_CLEANUP_SUPPORTED;
}


int
PyUnicode_FSDecoder(PyObject* arg, void* addr)
{
    if (arg == NULL) {
        Py_DECREF(*(PyObject**)addr);
        *(PyObject**)addr = NULL;
        return 1;
    }

    PyObject *path = PyOS_FSPath(arg);
    if (path == NULL) {
        return 0;
    }

    PyObject *output = NULL;
    if (PyUnicode_Check(path)) {
        output = path;
    }
    else if (PyBytes_Check(path)) {
        output = PyUnicode_DecodeFSDefaultAndSize(PyBytes_AS_STRING(path),
                                                  PyBytes_GET_SIZE(path));
        Py_DECREF(path);
        if (!output) {
            return 0;
        }
    }
    else {
        PyErr_Format(PyExc_TypeError,
                     "path should be string, bytes, or os.PathLike, not %.200s",
                     Py_TYPE(arg)->tp_name);
        Py_DECREF(path);
        return 0;
    }

    if (PyUnicode_FindChar(output, 0, 0, PyUnicode_GET_LENGTH(output), 1) >= 0) {
        PyErr_SetString(PyExc_ValueError, "embedded null character");
        Py_DECREF(output);
        return 0;
    }
    *(PyObject**)addr = output;
    return Py_CLEANUP_SUPPORTED;
}


/* Make sure that PyUnicode_UTF8() does not return NULL. */
static int
unicode_ensure_utf8(PyObject *unicode)
{
    if (PyUnicode_UTF8(unicode) != NULL) {
        return 0;
    }
    if (_PyUnicode_AsSurrogatepassUTF8(unicode, NULL) == NULL) {
        return -1;
    }
    if (PyUnicode_UTF8(unicode) == NULL) {
        /* There are surrogates: raise UnicodeEncodeError. */
        PyObject *bytes = unicode_encode_utf8(unicode, _Py_ERROR_STRICT, NULL);
        assert(bytes == NULL);
        Py_XDECREF(bytes);
        return -1;
    }
    return 0;
}

const char *
PyUnicode_AsUTF8AndSize(PyObject *unicode, Py_ssize_t *psize)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        if (psize) {
            *psize = -1;
        }
        return NULL;
    }

    if (unicode_ensure_utf8(unicode) == -1) {
        if (psize) {
            *psize = -1;
        }
        return NULL;
    }

    if (psize) {
        *psize = PyUnicode_UTF8_LENGTH(unicode);
    }
    return PyUnicode_UTF8(unicode);
}

const char *
PyUnicode_AsUTF8(PyObject *unicode)
{
    return PyUnicode_AsUTF8AndSize(unicode, NULL);
}

const char *
_PyUnicode_AsUTF8NoNUL(PyObject *unicode)
{
    Py_ssize_t size;
    const char *s = PyUnicode_AsUTF8AndSize(unicode, &size);
    if (s && strlen(s) != (size_t)size) {
        PyErr_SetString(PyExc_ValueError, "embedded null character");
        return NULL;
    }
    return s;
}

/*
PyUnicode_GetSize() has been deprecated since Python 3.3
because it returned length of Py_UNICODE.

But this function is part of stable abi, because it doesn't
include Py_UNICODE in signature and it was not excluded from
stable ABI in PEP 384.
*/
PyAPI_FUNC(Py_ssize_t)
PyUnicode_GetSize(PyObject *unicode)
{
    PyErr_SetString(PyExc_RuntimeError,
                    "PyUnicode_GetSize has been removed.");
    return -1;
}

Py_ssize_t
PyUnicode_GetLength(PyObject *unicode)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return -1;
    }
    return PyUnicode_GET_LENGTH(unicode);
}

Py_UCS4
PyUnicode_ReadChar(PyObject *unicode, Py_ssize_t index)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return (Py_UCS4)-1;
    }
    if (index < 0 || index >= PyUnicode_GET_LENGTH(unicode)) {
        PyErr_SetString(PyExc_IndexError, "string index out of range");
        return (Py_UCS4)-1;
    }
    return PyUnicode_READ_CHAR(unicode, index);
}

int
PyUnicode_WriteChar(PyObject *unicode, Py_ssize_t index, Py_UCS4 ch)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return -1;
    }
    if (index < 0 || index >= PyUnicode_GET_LENGTH(unicode)) {
        PyErr_SetString(PyExc_IndexError, "string index out of range");
        return -1;
    }
    if (unicode_check_modifiable(unicode))
        return -1;
    if (ch > PyUnicode_MAX_CHAR_VALUE(unicode)) {
        PyErr_SetString(PyExc_ValueError, "character out of range");
        return -1;
    }
    PyUnicode_WRITE(PyUnicode_KIND(unicode), PyUnicode_DATA(unicode),
                    index, ch);
    return 0;
}

const char *
PyUnicode_GetDefaultEncoding(void)
{
    return "utf-8";
}

/* create or adjust a UnicodeDecodeError */
static void
make_decode_exception(PyObject **exceptionObject,
                      const char *encoding,
                      const char *input, Py_ssize_t length,
                      Py_ssize_t startpos, Py_ssize_t endpos,
                      const char *reason)
{
    if (*exceptionObject == NULL) {
        *exceptionObject = PyUnicodeDecodeError_Create(
            encoding, input, length, startpos, endpos, reason);
    }
    else {
        if (PyUnicodeDecodeError_SetStart(*exceptionObject, startpos))
            goto onError;
        if (PyUnicodeDecodeError_SetEnd(*exceptionObject, endpos))
            goto onError;
        if (PyUnicodeDecodeError_SetReason(*exceptionObject, reason))
            goto onError;
    }
    return;

onError:
    Py_CLEAR(*exceptionObject);
}

#ifdef MS_WINDOWS
static int
widechar_resize(wchar_t **buf, Py_ssize_t *size, Py_ssize_t newsize)
{
    if (newsize > *size) {
        wchar_t *newbuf = *buf;
        if (PyMem_Resize(newbuf, wchar_t, newsize) == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        *buf = newbuf;
    }
    *size = newsize;
    return 0;
}

/* error handling callback helper:
   build arguments, call the callback and check the arguments,
   if no exception occurred, copy the replacement to the output
   and adjust various state variables.
   return 0 on success, -1 on error
*/

static int
unicode_decode_call_errorhandler_wchar(
    const char *errors, PyObject **errorHandler,
    const char *encoding, const char *reason,
    const char **input, const char **inend, Py_ssize_t *startinpos,
    Py_ssize_t *endinpos, PyObject **exceptionObject, const char **inptr,
    wchar_t **buf, Py_ssize_t *bufsize, Py_ssize_t *outpos)
{
    static const char *argparse = "Un;decoding error handler must return (str, int) tuple";

    PyObject *restuple = NULL;
    PyObject *repunicode = NULL;
    Py_ssize_t outsize;
    Py_ssize_t insize;
    Py_ssize_t requiredsize;
    Py_ssize_t newpos;
    PyObject *inputobj = NULL;
    Py_ssize_t repwlen;

    if (*errorHandler == NULL) {
        *errorHandler = PyCodec_LookupError(errors);
        if (*errorHandler == NULL)
            goto onError;
    }

    make_decode_exception(exceptionObject,
        encoding,
        *input, *inend - *input,
        *startinpos, *endinpos,
        reason);
    if (*exceptionObject == NULL)
        goto onError;

    restuple = PyObject_CallOneArg(*errorHandler, *exceptionObject);
    if (restuple == NULL)
        goto onError;
    if (!PyTuple_Check(restuple)) {
        PyErr_SetString(PyExc_TypeError, &argparse[3]);
        goto onError;
    }
    if (!PyArg_ParseTuple(restuple, argparse, &repunicode, &newpos))
        goto onError;

    /* Copy back the bytes variables, which might have been modified by the
       callback */
    inputobj = PyUnicodeDecodeError_GetObject(*exceptionObject);
    if (!inputobj)
        goto onError;
    *input = PyBytes_AS_STRING(inputobj);
    insize = PyBytes_GET_SIZE(inputobj);
    *inend = *input + insize;
    /* we can DECREF safely, as the exception has another reference,
       so the object won't go away. */
    Py_DECREF(inputobj);

    if (newpos<0)
        newpos = insize+newpos;
    if (newpos<0 || newpos>insize) {
        PyErr_Format(PyExc_IndexError, "position %zd from error handler out of bounds", newpos);
        goto onError;
    }

    repwlen = PyUnicode_AsWideChar(repunicode, NULL, 0);
    if (repwlen < 0)
        goto onError;
    repwlen--;
    /* need more space? (at least enough for what we
       have+the replacement+the rest of the string (starting
       at the new input position), so we won't have to check space
       when there are no errors in the rest of the string) */
    requiredsize = *outpos;
    if (requiredsize > PY_SSIZE_T_MAX - repwlen)
        goto overflow;
    requiredsize += repwlen;
    if (requiredsize > PY_SSIZE_T_MAX - (insize - newpos))
        goto overflow;
    requiredsize += insize - newpos;
    outsize = *bufsize;
    if (requiredsize > outsize) {
        if (outsize <= PY_SSIZE_T_MAX/2 && requiredsize < 2*outsize)
            requiredsize = 2*outsize;
        if (widechar_resize(buf, bufsize, requiredsize) < 0) {
            goto onError;
        }
    }
    PyUnicode_AsWideChar(repunicode, *buf + *outpos, repwlen);
    *outpos += repwlen;
    *endinpos = newpos;
    *inptr = *input + newpos;

    /* we made it! */
    Py_DECREF(restuple);
    return 0;

  overflow:
    PyErr_SetString(PyExc_OverflowError,
                    "decoded result is too long for a Python string");

  onError:
    Py_XDECREF(restuple);
    return -1;
}
#endif   /* MS_WINDOWS */

static int
unicode_decode_call_errorhandler_writer(
    const char *errors, PyObject **errorHandler,
    const char *encoding, const char *reason,
    const char **input, const char **inend, Py_ssize_t *startinpos,
    Py_ssize_t *endinpos, PyObject **exceptionObject, const char **inptr,
    _PyUnicodeWriter *writer /* PyObject **output, Py_ssize_t *outpos */)
{
    static const char *argparse = "Un;decoding error handler must return (str, int) tuple";

    PyObject *restuple = NULL;
    PyObject *repunicode = NULL;
    Py_ssize_t insize;
    Py_ssize_t newpos;
    PyObject *inputobj = NULL;

    if (*errorHandler == NULL) {
        *errorHandler = PyCodec_LookupError(errors);
        if (*errorHandler == NULL)
            goto onError;
    }

    make_decode_exception(exceptionObject,
        encoding,
        *input, *inend - *input,
        *startinpos, *endinpos,
        reason);
    if (*exceptionObject == NULL)
        goto onError;

    restuple = PyObject_CallOneArg(*errorHandler, *exceptionObject);
    if (restuple == NULL)
        goto onError;
    if (!PyTuple_Check(restuple)) {
        PyErr_SetString(PyExc_TypeError, &argparse[3]);
        goto onError;
    }
    if (!PyArg_ParseTuple(restuple, argparse, &repunicode, &newpos))
        goto onError;

    /* Copy back the bytes variables, which might have been modified by the
       callback */
    inputobj = PyUnicodeDecodeError_GetObject(*exceptionObject);
    if (!inputobj)
        goto onError;
    *input = PyBytes_AS_STRING(inputobj);
    insize = PyBytes_GET_SIZE(inputobj);
    *inend = *input + insize;
    /* we can DECREF safely, as the exception has another reference,
       so the object won't go away. */
    Py_DECREF(inputobj);

    if (newpos<0)
        newpos = insize+newpos;
    if (newpos<0 || newpos>insize) {
        PyErr_Format(PyExc_IndexError, "position %zd from error handler out of bounds", newpos);
        goto onError;
    }

    /* Replacement and subsequent decoded characters reserve their own bytes. */
    writer->overallocate = 1;
    if (_PyUnicodeWriter_WriteStr(writer, repunicode) == -1)
        goto onError;

    *endinpos = newpos;
    *inptr = *input + newpos;

    /* we made it! */
    Py_DECREF(restuple);
    return 0;

  onError:
    Py_XDECREF(restuple);
    return -1;
}

/* --- UTF-7 Codec -------------------------------------------------------- */

/* See RFC2152 for details.  We encode conservatively and decode liberally. */

/* Three simple macros defining base-64. */

/* Is c a base-64 character? */

#define IS_BASE64(c) \
    (((c) >= 'A' && (c) <= 'Z') ||     \
     ((c) >= 'a' && (c) <= 'z') ||     \
     ((c) >= '0' && (c) <= '9') ||     \
     (c) == '+' || (c) == '/')

/* given that c is a base-64 character, what is its base-64 value? */

#define FROM_BASE64(c)                                                  \
    (((c) >= 'A' && (c) <= 'Z') ? (c) - 'A' :                           \
     ((c) >= 'a' && (c) <= 'z') ? (c) - 'a' + 26 :                      \
     ((c) >= '0' && (c) <= '9') ? (c) - '0' + 52 :                      \
     (c) == '+' ? 62 : 63)

/* What is the base-64 character of the bottom 6 bits of n? */

#define TO_BASE64(n)  \
    ("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[(n) & 0x3f])

/* DECODE_DIRECT: this byte encountered in a UTF-7 string should be
 * decoded as itself.  We are permissive on decoding; the only ASCII
 * byte not decoding to itself is the + which begins a base64
 * string. */

#define DECODE_DIRECT(c)                                \
    ((c) <= 127 && (c) != '+')

/* The UTF-7 encoder treats ASCII characters differently according to
 * whether they are Set D, Set O, Whitespace, or special (i.e. none of
 * the above).  See RFC2152.  This array identifies these different
 * sets:
 * 0 : "Set D"
 *     alphanumeric and '(),-./:?
 * 1 : "Set O"
 *     !"#$%&*;<=>@[]^_`{|}
 * 2 : "whitespace"
 *     ht nl cr sp
 * 3 : special (must be base64 encoded)
 *     everything else (i.e. +\~ and non-printing codes 0-8 11-12 14-31 127)
 */

static
char utf7_category[128] = {
/* nul soh stx etx eot enq ack bel bs  ht  nl  vt  np  cr  so  si  */
    3,  3,  3,  3,  3,  3,  3,  3,  3,  2,  2,  3,  3,  2,  3,  3,
/* dle dc1 dc2 dc3 dc4 nak syn etb can em  sub esc fs  gs  rs  us  */
    3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,
/* sp   !   "   #   $   %   &   '   (   )   *   +   ,   -   .   /  */
    2,  1,  1,  1,  1,  1,  1,  0,  0,  0,  1,  3,  0,  0,  0,  0,
/*  0   1   2   3   4   5   6   7   8   9   :   ;   <   =   >   ?  */
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  1,  1,  1,  1,  0,
/*  @   A   B   C   D   E   F   G   H   I   J   K   L   M   N   O  */
    1,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
/*  P   Q   R   S   T   U   V   W   X   Y   Z   [   \   ]   ^   _  */
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  1,  3,  1,  1,  1,
/*  `   a   b   c   d   e   f   g   h   i   j   k   l   m   n   o  */
    1,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
/*  p   q   r   s   t   u   v   w   x   y   z   {   |   }   ~  del */
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  1,  1,  1,  3,  3,
};

/* ENCODE_DIRECT: this character should be encoded as itself.  The
 * answer depends on whether we are encoding set O as itself, and also
 * on whether we are encoding whitespace as itself.  RFC 2152 makes it
 * clear that the answers to these questions vary between
 * applications, so this code needs to be flexible.  */

#define ENCODE_DIRECT(c) \
    ((c) < 128 && (c) > 0 && ((utf7_category[(c)] != 3)))

PyObject *
PyUnicode_DecodeUTF7(const char *s,
                     Py_ssize_t size,
                     const char *errors)
{
    return PyUnicode_DecodeUTF7Stateful(s, size, errors, NULL);
}

/* The decoder.  The only state we preserve is our read position,
 * i.e. how many characters we have consumed.  So if we end in the
 * middle of a shift sequence we have to back off the read position
 * and the output to the beginning of the sequence, otherwise we lose
 * all the shift state (seen bits, number of bits seen, high
 * surrogate). */

PyObject *
PyUnicode_DecodeUTF7Stateful(const char *s,
                             Py_ssize_t size,
                             const char *errors,
                             Py_ssize_t *consumed)
{
    const char *starts = s;
    Py_ssize_t startinpos;
    Py_ssize_t endinpos;
    const char *e;
    _PyUnicodeWriter writer;
    const char *errmsg = "";
    int inShift = 0;
    Py_ssize_t shiftOutStart;
    unsigned int base64bits = 0;
    unsigned long base64buffer = 0;
    Py_UCS4 surrogate = 0;
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;

    if (size == 0) {
        if (consumed)
            *consumed = 0;
        _Py_RETURN_UNICODE_EMPTY();
    }

    /* Start off assuming it's all ASCII. Widen later as necessary. */
    _PyUnicodeWriter_Init(&writer);
    writer.min_length = size;

    shiftOutStart = 0;
    e = s + size;

    while (s < e) {
        Py_UCS4 ch;
      restart:
        ch = (unsigned char) *s;

        if (inShift) { /* in a base-64 section */
            if (IS_BASE64(ch)) { /* consume a base-64 character */
                base64buffer = (base64buffer << 6) | FROM_BASE64(ch);
                base64bits += 6;
                s++;
                if (base64bits >= 16) {
                    /* we have enough bits for a UTF-16 value */
                    Py_UCS4 outCh = (Py_UCS4)(base64buffer >> (base64bits-16));
                    base64bits -= 16;
                    base64buffer &= (1 << base64bits) - 1; /* clear high bits */
                    assert(outCh <= 0xffff);
                    if (surrogate) {
                        /* expecting a second surrogate */
                        if (Py_UNICODE_IS_LOW_SURROGATE(outCh)) {
                            Py_UCS4 ch2 = Py_UNICODE_JOIN_SURROGATES(surrogate, outCh);
                            if (_PyUnicodeWriter_WriteCharInline(&writer, ch2) < 0)
                                goto onError;
                            surrogate = 0;
                            continue;
                        }
                        else {
                            if (_PyUnicodeWriter_WriteCharInline(&writer, surrogate) < 0)
                                goto onError;
                            surrogate = 0;
                        }
                    }
                    if (Py_UNICODE_IS_HIGH_SURROGATE(outCh)) {
                        /* first surrogate */
                        surrogate = outCh;
                    }
                    else {
                        if (_PyUnicodeWriter_WriteCharInline(&writer, outCh) < 0)
                            goto onError;
                    }
                }
            }
            else { /* now leaving a base-64 section */
                inShift = 0;
                if (base64bits > 0) { /* left-over bits */
                    if (base64bits >= 6) {
                        /* We've seen at least one base-64 character */
                        s++;
                        errmsg = "partial character in shift sequence";
                        goto utf7Error;
                    }
                    else {
                        /* Some bits remain; they should be zero */
                        if (base64buffer != 0) {
                            s++;
                            errmsg = "non-zero padding bits in shift sequence";
                            goto utf7Error;
                        }
                    }
                }
                if (surrogate && DECODE_DIRECT(ch)) {
                    if (_PyUnicodeWriter_WriteCharInline(&writer, surrogate) < 0)
                        goto onError;
                }
                surrogate = 0;
                if (ch == '-') {
                    /* '-' is absorbed; other terminating
                       characters are preserved */
                    s++;
                }
            }
        }
        else if ( ch == '+' ) {
            startinpos = s-starts;
            s++; /* consume '+' */
            if (s < e && *s == '-') { /* '+-' encodes '+' */
                s++;
                if (_PyUnicodeWriter_WriteCharInline(&writer, '+') < 0)
                    goto onError;
            }
            else if (s < e && !IS_BASE64(*s)) {
                s++;
                errmsg = "ill-formed sequence";
                goto utf7Error;
            }
            else { /* begin base64-encoded section */
                inShift = 1;
                surrogate = 0;
                shiftOutStart = writer.pos;
                base64bits = 0;
                base64buffer = 0;
            }
        }
        else if (DECODE_DIRECT(ch)) { /* character decodes as itself */
            s++;
            if (_PyUnicodeWriter_WriteCharInline(&writer, ch) < 0)
                goto onError;
        }
        else {
            startinpos = s-starts;
            s++;
            errmsg = "unexpected special character";
            goto utf7Error;
        }
        continue;
utf7Error:
        endinpos = s-starts;
        if (unicode_decode_call_errorhandler_writer(
                errors, &errorHandler,
                "utf7", errmsg,
                &starts, &e, &startinpos, &endinpos, &exc, &s,
                &writer))
            goto onError;
    }

    /* end of string */

    if (inShift && !consumed) { /* in shift sequence, no more to follow */
        /* if we're in an inconsistent state, that's an error */
        inShift = 0;
        if (surrogate ||
                (base64bits >= 6) ||
                (base64bits > 0 && base64buffer != 0)) {
            endinpos = size;
            if (unicode_decode_call_errorhandler_writer(
                    errors, &errorHandler,
                    "utf7", "unterminated shift sequence",
                    &starts, &e, &startinpos, &endinpos, &exc, &s,
                    &writer))
                goto onError;
            if (s < e)
                goto restart;
        }
    }

    /* return state */
    if (consumed) {
        if (inShift) {
            *consumed = startinpos;

            Py_XDECREF(errorHandler);
            Py_XDECREF(exc);
            return _PyUnicodeWriter_FinishWithSize(&writer, shiftOutStart);
        }
        else {
            *consumed = s-starts;
        }
    }

    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return _PyUnicodeWriter_Finish(&writer);

  onError:
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    _PyUnicodeWriter_Dealloc(&writer);
    return NULL;
}


PyObject *
_PyUnicode_EncodeUTF7(PyObject *str,
                      const char *errors)
{
    Py_ssize_t len = PyUnicode_GET_LENGTH(str);
    if (len == 0) {
        return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);
    }
    unicode_scan reader;
    unicode_scan_init(&reader, str);

    /* It might be possible to tighten this worst case */
    if (len > PY_SSIZE_T_MAX / 8) {
        return PyErr_NoMemory();
    }
    PyBytesWriter *writer = PyBytesWriter_Create(len * 8);
    if (writer == NULL) {
        return NULL;
    }

    int inShift = 0;
    unsigned int base64bits = 0;
    unsigned long base64buffer = 0;
    char *out = PyBytesWriter_GetData(writer);
    for (Py_ssize_t i = 0; i < len; ++i) {
        Py_UCS4 ch = unicode_scan_next(&reader, i);

        if (inShift) {
            if (ENCODE_DIRECT(ch)) {
                /* shifting out */
                if (base64bits) { /* output remaining bits */
                    *out++ = TO_BASE64(base64buffer << (6-base64bits));
                    base64buffer = 0;
                    base64bits = 0;
                }
                inShift = 0;
                /* Characters not in the BASE64 set implicitly unshift the sequence
                   so no '-' is required, except if the character is itself a '-' */
                if (IS_BASE64(ch) || ch == '-') {
                    *out++ = '-';
                }
                *out++ = (char) ch;
            }
            else {
                goto encode_char;
            }
        }
        else { /* not in a shift sequence */
            if (ch == '+') {
                *out++ = '+';
                *out++ = '-';
            }
            else if (ENCODE_DIRECT(ch)) {
                *out++ = (char) ch;
            }
            else {
                *out++ = '+';
                inShift = 1;
                goto encode_char;
            }
        }
        continue;
encode_char:
        if (ch >= 0x10000) {
            assert(ch <= MAX_UNICODE);

            /* code first surrogate */
            base64bits += 16;
            base64buffer = (base64buffer << 16) | Py_UNICODE_HIGH_SURROGATE(ch);
            while (base64bits >= 6) {
                *out++ = TO_BASE64(base64buffer >> (base64bits-6));
                base64bits -= 6;
            }
            /* prepare second surrogate */
            ch = Py_UNICODE_LOW_SURROGATE(ch);
        }
        base64bits += 16;
        base64buffer = (base64buffer << 16) | ch;
        while (base64bits >= 6) {
            *out++ = TO_BASE64(base64buffer >> (base64bits-6));
            base64bits -= 6;
        }
    }
    if (base64bits)
        *out++= TO_BASE64(base64buffer << (6-base64bits) );
    if (inShift)
        *out++ = '-';
    return PyBytesWriter_FinishWithPointer(writer, out);
}

#undef IS_BASE64
#undef FROM_BASE64
#undef TO_BASE64
#undef DECODE_DIRECT
#undef ENCODE_DIRECT

/* --- UTF-8 Codec -------------------------------------------------------- */

PyObject *
PyUnicode_DecodeUTF8(const char *s,
                     Py_ssize_t size,
                     const char *errors)
{
    return PyUnicode_DecodeUTF8Stateful(s, size, errors, NULL);
}

#if (SIZEOF_SIZE_T == 8)
/* Mask to quickly check whether a C 'size_t' contains a
   non-ASCII, UTF8-encoded char. */
# define ASCII_CHAR_MASK 0x8080808080808080ULL
#elif (SIZEOF_SIZE_T == 4)
# define ASCII_CHAR_MASK 0x80808080U
#else
# error C 'size_t' size should be either 4 or 8!
#endif

#if (defined(__clang__) || defined(__GNUC__))
#define HAVE_CTZ 1
static inline unsigned int
ctz(size_t v)
{
    return __builtin_ctzll((unsigned long long)v);
}
#elif defined(_MSC_VER)
#define HAVE_CTZ 1
static inline unsigned int
ctz(size_t v)
{
    unsigned long pos;
#if SIZEOF_SIZE_T == 4
    _BitScanForward(&pos, v);
#else
    _BitScanForward64(&pos, v);
#endif /* SIZEOF_SIZE_T */
    return pos;
}
#else
#define HAVE_CTZ 0
#endif

#if HAVE_CTZ && PY_LITTLE_ENDIAN
// load p[0]..p[size-1] as a size_t without unaligned access nor read ahead.
static size_t
load_unaligned(const unsigned char *p, size_t size)
{
    union {
        size_t s;
        unsigned char b[SIZEOF_SIZE_T];
    } u;
    u.s = 0;
    // This switch statement assumes little endian because:
    // * union is faster than bitwise or and shift.
    // * big endian machine is rare and hard to maintain.
    switch (size) {
    default:
#if SIZEOF_SIZE_T == 8
    case 8:
        u.b[7] = p[7];
        _Py_FALLTHROUGH;
    case 7:
        u.b[6] = p[6];
        _Py_FALLTHROUGH;
    case 6:
        u.b[5] = p[5];
        _Py_FALLTHROUGH;
    case 5:
        u.b[4] = p[4];
        _Py_FALLTHROUGH;
#endif
    case 4:
        u.b[3] = p[3];
        _Py_FALLTHROUGH;
    case 3:
        u.b[2] = p[2];
        _Py_FALLTHROUGH;
    case 2:
        u.b[1] = p[1];
        _Py_FALLTHROUGH;
    case 1:
        u.b[0] = p[0];
        break;
    case 0:
        break;
    }
    return u.s;
}
#endif

/*
 * Find the first non-ASCII character in a byte sequence.
 *
 * This function scans a range of bytes from `start` to `end` and returns the
 * index of the first byte that is not an ASCII character (i.e., has the most
 * significant bit set). If all characters in the range are ASCII, it returns
 * `end - start`.
 */
static Py_ssize_t
find_first_nonascii(const unsigned char *start, const unsigned char *end)
{
    // The search is done in `size_t` chunks.
    // The start and end might not be aligned at `size_t` boundaries,
    // so they're handled specially.

    const unsigned char *p = start;

    if (end - start >= SIZEOF_SIZE_T) {
        // Avoid unaligned read.
#if PY_LITTLE_ENDIAN && HAVE_CTZ
        size_t u;
        memcpy(&u, p, sizeof(size_t));
        u &= ASCII_CHAR_MASK;
        if (u) {
            return (ctz(u) - 7) / 8;
        }
        p = _Py_ALIGN_DOWN(p + SIZEOF_SIZE_T, SIZEOF_SIZE_T);
#else /* PY_LITTLE_ENDIAN && HAVE_CTZ */
        const unsigned char *p2 = _Py_ALIGN_UP(p, SIZEOF_SIZE_T);
        while (p < p2) {
            if (*p & 0x80) {
                return p - start;
            }
            p++;
        }
#endif

        // Long ASCII runs: test eight words per branch.
        for (; end - p >= 8 * SIZEOF_SIZE_T; p += 8 * SIZEOF_SIZE_T) {
            const size_t *w = (const size_t *)p;
            if ((w[0] | w[1] | w[2] | w[3] |
                 w[4] | w[5] | w[6] | w[7]) & ASCII_CHAR_MASK)
            {
                break;
            }
        }

        const unsigned char *e = end - SIZEOF_SIZE_T;
        while (p <= e) {
            size_t u = (*(const size_t *)p) & ASCII_CHAR_MASK;
            if (u) {
#if PY_LITTLE_ENDIAN && HAVE_CTZ
                return p - start + (ctz(u) - 7) / 8;
#else
                // big endian and minor compilers are difficult to test.
                // fallback to per byte check.
                break;
#endif
            }
            p += SIZEOF_SIZE_T;
        }
    }
#if PY_LITTLE_ENDIAN && HAVE_CTZ
    assert((end - p) < SIZEOF_SIZE_T);
    // we can not use *(const size_t*)p to avoid buffer overrun.
    size_t u = load_unaligned(p, end - p) & ASCII_CHAR_MASK;
    if (u) {
        return p - start + (ctz(u) - 7) / 8;
    }
    return end - start;
#else
    while (p < end) {
        if (*p & 0x80) {
            break;
        }
        p++;
    }
    return p - start;
#endif
}

/* Return the width of the valid UTF-8 sequence that starts with the non-ASCII
   byte at `p`, 0 if the data ends within the sequence, -1 for an invalid start
   byte, or -n if byte n of the sequence is not a valid continuation byte. */
static inline int
unicode_utf8_sequence(const unsigned char *p, const unsigned char *end)
{
    unsigned int ch = p[0];
    if (ch < 0xc2 || ch > 0xf4) {
        return -1;
    }
    if (end - p < 2) {
        return 0;
    }
    unsigned int c1 = p[1];
    if ((c1 & 0xc0) != 0x80 ||
        (ch == 0xe0 && c1 < 0xa0) ||
        (ch == 0xed && c1 >= 0xa0) ||
        (ch == 0xf0 && c1 < 0x90) || (ch == 0xf4 && c1 >= 0x90)) {
        return -2;
    }
    if (ch < 0xe0) {
        return 2;
    }
    if (end - p < 3) {
        return 0;
    }
    if ((p[2] & 0xc0) != 0x80) {
        return -3;
    }
    if (ch < 0xf0) {
        return 3;
    }
    if (end - p < 4) {
        return 0;
    }
    return (p[3] & 0xc0) == 0x80 ? 4 : -4;
}

/* Validate before copying a UTF-8 payload, and return the end of its valid
   part.  Invalid and truncated sequences are handled by the existing decoder,
   preserving its error-handler and consumed-byte semantics.
   The character width is derived from the largest leading byte, so code
   points are never assembled. */
static const unsigned char *
unicode_validate_utf8(const unsigned char *p, const unsigned char *end,
                      Py_ssize_t *plength, Py_UCS4 *maxchar,
                      int allow_surrogates, int *has_surrogates)
{
    Py_ssize_t length = *plength;
    unsigned int maxlead = 0;
    int surrogates = 0;
    while (p < end) {
        unsigned int ch = *p;
        if (ch < 0x80) {
            if (end - p >= SIZEOF_SIZE_T) {
                size_t w;
                memcpy(&w, p, sizeof(w));
                w &= ASCII_CHAR_MASK;
                if (w == 0) {
                    p += SIZEOF_SIZE_T;
                    length += SIZEOF_SIZE_T;
                    continue;
                }
#if PY_LITTLE_ENDIAN && HAVE_CTZ
                Py_ssize_t n = (ctz(w) - 7) / 8;
                p += n;
                length += n;
                continue;
#endif
            }
            p++;
            length++;
            continue;
        }
        if (ch < 0xe0) {
            if (ch < 0xc2 || end - p < 2 || (p[1] & 0xc0) != 0x80) {
                break;
            }
            p += 2;
        }
        else if (ch < 0xf0) {
            if (end - p < 3) {
                break;
            }
            unsigned int c1 = p[1];
            if ((c1 & 0xc0) != 0x80 || (p[2] & 0xc0) != 0x80 ||
                (ch == 0xe0 && c1 < 0xa0)) {
                break;
            }
            if (ch == 0xed && c1 >= 0xa0) {
                if (!allow_surrogates) {
                    break;
                }
                surrogates = 1;
            }
            p += 3;
        }
        else {
            if (ch > 0xf4 || end - p < 4) {
                break;
            }
            unsigned int c1 = p[1];
            if ((c1 & 0xc0) != 0x80 || (p[2] & 0xc0) != 0x80 ||
                (p[3] & 0xc0) != 0x80 ||
                (ch == 0xf0 && c1 < 0x90) || (ch == 0xf4 && c1 >= 0x90)) {
                break;
            }
            p += 4;
        }
        if (ch > maxlead) {
            maxlead = ch;
        }
        length++;
    }
    *plength = length;
    *maxchar = maxlead < 0xc4 ? 0xff : maxlead < 0xf0 ? 0xffff : MAX_UNICODE;
    *has_surrogates = surrogates;
    return p;
}

static Py_ssize_t
ascii_decode(const char *start, const char *end, Py_UCS1 *dest)
{
    Py_ssize_t pos = find_first_nonascii((const unsigned char*)start,
                                         (const unsigned char*)end);
    memcpy(dest, start, pos);
    return pos;
}

static int
unicode_decode_utf8_impl(_PyUnicodeWriter *writer,
                         const char *starts, const char *s, const char *end,
                         _Py_error_handler error_handler,
                         const char *errors,
                         Py_ssize_t *consumed)
{
    Py_ssize_t startinpos, endinpos;
    const char *errmsg = "";
    PyObject *error_handler_obj = NULL;
    PyObject *exc = NULL;

    while (s < end) {
        Py_UCS4 ch;
        unsigned char lead = (unsigned char)*s;
        if (lead < 0x80) {
            Py_ssize_t count = find_first_nonascii((const unsigned char *)s,
                                                   (const unsigned char *)end);
            if (_PyUnicodeWriter_WriteUTF8(writer, s, count, count) < 0)
                goto onError;
            s += count;
            continue;
        }
        int width = unicode_utf8_sequence((const unsigned char *)s,
                                          (const unsigned char *)end);
        if (width > 0) {
            if (_PyUnicodeWriter_WriteUTF8(writer, s, width, 1) < 0)
                goto onError;
            s += width;
            continue;
        }
        ch = -width;

        switch (ch) {
        case 0:
            if (s == end || consumed)
                goto End;
            errmsg = "unexpected end of data";
            startinpos = s - starts;
            endinpos = end - starts;
            break;
        case 1:
            errmsg = "invalid start byte";
            startinpos = s - starts;
            endinpos = startinpos + 1;
            break;
        case 2:
            if (consumed && (unsigned char)s[0] == 0xED && end - s == 2
                && (unsigned char)s[1] >= 0xA0 && (unsigned char)s[1] <= 0xBF)
            {
                /* Truncated surrogate code in range D800-DFFF */
                goto End;
            }
            _Py_FALLTHROUGH;
        case 3:
        case 4:
            errmsg = "invalid continuation byte";
            startinpos = s - starts;
            endinpos = startinpos + ch - 1;
            break;
        default:
            Py_UNREACHABLE();
        }

        if (error_handler == _Py_ERROR_UNKNOWN)
            error_handler = _Py_GetErrorHandler(errors);

        switch (error_handler) {
        case _Py_ERROR_IGNORE:
            s += (endinpos - startinpos);
            break;

        case _Py_ERROR_REPLACE:
            if (_PyUnicodeWriter_WriteCharInline(writer, 0xfffd) < 0)
                goto onError;
            s += (endinpos - startinpos);
            break;

        case _Py_ERROR_SURROGATEESCAPE:
        {
            Py_ssize_t i;

            for (i=startinpos; i<endinpos; i++) {
                ch = (Py_UCS4)(unsigned char)(starts[i]);
                if (_PyUnicodeWriter_WriteCharInline(writer, ch + 0xdc00) < 0)
                    goto onError;
            }
            s += (endinpos - startinpos);
            break;
        }

        default:
            if (unicode_decode_call_errorhandler_writer(
                    errors, &error_handler_obj,
                    "utf-8", errmsg,
                    &starts, &end, &startinpos, &endinpos, &exc, &s,
                    writer)) {
                goto onError;
            }

            if (_PyUnicodeWriter_PrepareUTF8(writer, end - s) < 0) {
                goto onError;
            }
        }
    }

End:
    if (consumed)
        *consumed = s - starts;

    Py_XDECREF(error_handler_obj);
    Py_XDECREF(exc);
    return 0;

onError:
    Py_XDECREF(error_handler_obj);
    Py_XDECREF(exc);
    return -1;
}


static PyObject *
unicode_decode_utf8(const char *s, Py_ssize_t size,
                    _Py_error_handler error_handler, const char *errors,
                    Py_ssize_t *consumed)
{
    if (size == 0) {
        if (consumed) {
            *consumed = 0;
        }
        _Py_RETURN_UNICODE_EMPTY();
    }

    /* ASCII is equivalent to the first 128 ordinals in Unicode. */
    if (size == 1 && (unsigned char)s[0] < 128) {
        if (consumed) {
            *consumed = 1;
        }
        return get_latin1_char((unsigned char)s[0]);
    }

    // I don't know this check is necessary or not. But there is a test
    // case that requires size=PY_SSIZE_T_MAX cause MemoryError.
    if (PY_SSIZE_T_MAX - sizeof(PyCompactUnicodeObject) < (size_t)size) {
        PyErr_NoMemory();
        return NULL;
    }

    const char *starts = s;
    const char *end = s + size;

    Py_ssize_t pos = find_first_nonascii((const unsigned char*)starts, (const unsigned char*)end);
    if (pos == size) {  // fast path: ASCII string.
        PyObject *u = PyUnicode_New(size, 127);
        if (u == NULL) {
            return NULL;
        }
        memcpy(PyUnicode_1BYTE_DATA(u), s, size);
        if (consumed) {
            *consumed = size;
        }
        return u;
    }

    Py_ssize_t length = pos;
    Py_UCS4 maxchar = 127;
    int has_surrogates = 0;
    int allow_surrogates = error_handler == _Py_ERROR_SURROGATEPASS ||
        (errors != NULL && strcmp(errors, "surrogatepass") == 0);
    const char *valid = (const char *)unicode_validate_utf8(
        (const unsigned char *)s + pos, (const unsigned char *)end,
        &length, &maxchar, allow_surrogates, &has_surrogates);
    if (valid == end) {
        if (consumed != NULL) {
            *consumed = size;
        }
        if (length == 1 && maxchar < 256) {
            return get_latin1_char(((s[0] & 0x1f) << 6) | (s[1] & 0x3f));
        }
        PyCompactUnicodeObject *u = PyObject_Malloc(sizeof(*u) + size + 1);
        if (u == NULL) {
            return PyErr_NoMemory();
        }
        _PyObject_Init((PyObject *)u, &PyUnicode_Type);
        u->_base.length = length;
        u->_base.hash = -1;
        u->_base.state = (struct _PyUnicodeObject_state) {
            .kind = maxchar < 256 ? 1 : maxchar < 65536 ? 2 : 4,
            .compact = 1, .utf8_storage = 1,
            .has_surrogates = has_surrogates,
        };
        u->utf8_length = size;
        u->fsr = NULL;
        memcpy(u + 1, s, size);
        ((char *)(u + 1))[size] = 0;
        return (PyObject *)u;
    }

    if (has_surrogates) {
        /* The error handler is called for the surrogates too. */
        valid = s + pos;
        length = pos;
    }
    _PyUnicodeWriter writer;
    _PyUnicodeWriter_Init(&writer);
    writer.min_length = size;
    writer.overallocate = 1;
    if (_PyUnicodeWriter_WriteUTF8(&writer, s, valid - s, length) < 0) {
        _PyUnicodeWriter_Dealloc(&writer);
        return NULL;
    }
    s = valid;

    if (unicode_decode_utf8_impl(&writer, starts, s, end,
                                 error_handler, errors,
                                 consumed) < 0) {
        _PyUnicodeWriter_Dealloc(&writer);
        return NULL;
    }
    return _PyUnicodeWriter_Finish(&writer);
}


// Used by PyUnicodeWriter_WriteUTF8() and PyUnicodeWriter_DecodeUTF8Stateful()
int
_PyUnicode_DecodeUTF8Writer(_PyUnicodeWriter *writer,
                            const char *s, Py_ssize_t size,
                            _Py_error_handler error_handler, const char *errors,
                            Py_ssize_t *consumed)
{
    if (size == 0) {
        if (consumed) {
            *consumed = 0;
        }
        return 0;
    }

    Py_ssize_t old_pos = writer->pos;

    if (_PyUnicodeWriter_PrepareUTF8(writer, size) < 0) {
        goto error;
    }

    const char *starts = s;
    const char *end = s + size;
    int res = unicode_decode_utf8_impl(writer, starts, s, end,
                                       error_handler, errors, consumed);
    if (res < 0) {
        goto error;
    }
    return 0;

error:
    // Restore the writer to its previous state
    _PyUnicodeWriter_Truncate(writer, old_pos);
    if (consumed) {
        *consumed = 0;
    }
    return -1;
}


PyObject *
PyUnicode_DecodeUTF8Stateful(const char *s,
                             Py_ssize_t size,
                             const char *errors,
                             Py_ssize_t *consumed)
{
    return unicode_decode_utf8(s, size,
                               errors ? _Py_ERROR_UNKNOWN : _Py_ERROR_STRICT,
                               errors, consumed);
}


// UTF-8 decoder.
//
// Supported error handlers: "strict", "surrogateescape" and "surrogatepass".
//
// On success, write a pointer to a newly allocated wide character string into
// *wstr (use PyMem_RawFree() to free the memory), write the output length
// (in number of wchar_t units) into *wlen (if wlen is set), and return 0.
//
// On error, return a negative number.
//
// On memory allocation failure, return _Py_CODEC_MEMORY_ERROR.
//
// On decoding error (if errors is "strict"), return _Py_CODEC_DECODE_ERROR.
// If wlen is non-NULL, write the start of the illegal byte sequence into
// *wlen.
//
// Return _Py_CODEC_UNSUPPORTED_ERROR_HANDLER if errors error handler is not
// supported.
int
_Py_DecodeUTF8(const char *s, Py_ssize_t size, wchar_t **wstr, size_t *wlen,
               _Py_error_handler errors)
{
    assert(0 <= size);
    assert(s != NULL);
    assert(wstr != NULL);

    int surrogateescape = 0;
    int surrogatepass = 0;
    switch (errors)
    {
    case _Py_ERROR_STRICT:
        break;
    case _Py_ERROR_SURROGATEESCAPE:
        surrogateescape = 1;
        break;
    case _Py_ERROR_SURROGATEPASS:
        surrogatepass = 1;
        break;
    default:
        return _Py_CODEC_UNSUPPORTED_ERROR_HANDLER;
    }

    /* Note: size will always be longer than the resulting Unicode
       character count */
    if ((size_t)PY_SSIZE_T_MAX / sizeof(wchar_t) - 1 < (size_t)size) {
        return _Py_CODEC_MEMORY_ERROR;
    }
    wchar_t *unicode = PyMem_RawMalloc((size + 1) * sizeof(wchar_t));
    if (!unicode) {
        return _Py_CODEC_MEMORY_ERROR;
    }

    /* Unpack UTF-8 encoded data */
    const char *orig_s = s;
    const char *e = s + size;
    Py_ssize_t outpos = 0;
    while (s < e) {
        Py_UCS4 ch;
        if ((unsigned char)*s < 0x80) {
            unicode[outpos++] = (unsigned char)*s++;
        }
        else if (unicode_utf8_sequence((const unsigned char *)s,
                                       (const unsigned char *)e) > 0) {
            const unsigned char *p = (const unsigned char *)s;
            ch = unicode_utf8_next(&p);
            s = (const char *)p;
#if SIZEOF_WCHAR_T == 2
            if (ch > 0xFFFF) {
                /* write a surrogate pair */
                unicode[outpos++] = (wchar_t)Py_UNICODE_HIGH_SURROGATE(ch);
                ch = Py_UNICODE_LOW_SURROGATE(ch);
            }
#endif
            unicode[outpos++] = (wchar_t)ch;
        }
        else {
            if (surrogateescape) {
                unicode[outpos++] = 0xDC00 + (unsigned char)*s++;
            }
            else {
                /* Is it a valid three-byte code? */
                if (surrogatepass
                    && (e - s) >= 3
                    && (s[0] & 0xf0) == 0xe0
                    && (s[1] & 0xc0) == 0x80
                    && (s[2] & 0xc0) == 0x80)
                {
                    ch = ((s[0] & 0x0f) << 12) + ((s[1] & 0x3f) << 6) + (s[2] & 0x3f);
                    s += 3;
                    unicode[outpos++] = ch;
                }
                else {
                    PyMem_RawFree(unicode );
                    if (wlen != NULL) {
                        *wlen = s - orig_s;
                    }
                    return _Py_CODEC_DECODE_ERROR;
                }
            }
        }
    }
    unicode[outpos] = L'\0';
    if (wlen) {
        *wlen = outpos;
    }
    *wstr = unicode;
    return 0;
}


// Decode from UTF-8 with the "surrogateescape" error handler.
// On success, set *wlen and return a newly allocated string.
// On error, set *wlen to the error (_Py_CODEC_MEMORY_ERROR or
// _Py_CODEC_DECODE_ERROR) and the return NULL
wchar_t*
_Py_DecodeUTF8_surrogateescape(const char *arg, Py_ssize_t arglen,
                               size_t *wlen)
{
    wchar_t *wstr;
    int res = _Py_DecodeUTF8(arg, arglen, &wstr, wlen,
                             _Py_ERROR_SURROGATEESCAPE);
    if (res != 0) {
        /* _Py_DecodeUTF8() must support _Py_ERROR_SURROGATEESCAPE */
        assert(res != _Py_CODEC_UNSUPPORTED_ERROR_HANDLER);
        if (wlen) {
            *wlen = (size_t)res;
        }
        return NULL;
    }
    return wstr;
}


/* UTF-8 encoder.

   On success, return 0 and write the newly allocated character string (use
   PyMem_Free() to free the memory) into *str.

   On encoding failure, return _Py_CODEC_ENCODE_ERROR (-2) and write the
   position of the invalid surrogate character into *error_pos (if error_pos is
   set).

   On memory allocation failure, return _Py_CODEC_MEMORY_ERROR (-1).

   str and output_length must not be NULL
*/
int
_Py_EncodeUTF8(const wchar_t *text, char **str, size_t *output_length,
               size_t *error_pos, int raw_malloc, _Py_error_handler errors)
{
    assert(str != NULL);
    assert(output_length != NULL);

    // U+10ffff encoded to UTF-8 takes 4 bytes
    const size_t max_char_size = 4;
    size_t len = wcslen(text);

    int surrogateescape = 0;
    int surrogatepass = 0;
    switch (errors)
    {
    case _Py_ERROR_STRICT:
        break;
    case _Py_ERROR_SURROGATEESCAPE:
        surrogateescape = 1;
        break;
    case _Py_ERROR_SURROGATEPASS:
        surrogatepass = 1;
        break;
    default:
        return _Py_CODEC_UNSUPPORTED_ERROR_HANDLER;
    }

    if (len > (size_t)PY_SSIZE_T_MAX / max_char_size - 1) {
        return _Py_CODEC_MEMORY_ERROR;
    }
    char *bytes;
    if (raw_malloc) {
        bytes = PyMem_RawMalloc((len + 1) * max_char_size);
    }
    else {
        bytes = PyMem_Malloc((len + 1) * max_char_size);
    }
    if (bytes == NULL) {
        return _Py_CODEC_MEMORY_ERROR;
    }

    char *p = bytes;
    for (size_t i = 0; i < len; ) {
        Py_ssize_t ch_pos = i;
        Py_UCS4 ch = text[i];
        i++;
        if (sizeof(wchar_t) == 2
            && Py_UNICODE_IS_HIGH_SURROGATE(ch)
            && i < len
            && Py_UNICODE_IS_LOW_SURROGATE(text[i]))
        {
            ch = Py_UNICODE_JOIN_SURROGATES(ch, text[i]);
            i++;
        }

        if (ch < 0x80) {
            /* Encode ASCII */
            *p++ = (char) ch;
        }
        else if (ch < 0x0800) {
            /* Encode Latin-1 */
            *p++ = (char)(0xc0 | (ch >> 6));
            *p++ = (char)(0x80 | (ch & 0x3f));
        }
        else if (Py_UNICODE_IS_SURROGATE(ch) && !surrogatepass) {
            /* surrogateescape error handler */
            if (!surrogateescape || !(0xDC80 <= ch && ch <= 0xDCFF)) {
                if (error_pos != NULL) {
                    *error_pos = (size_t)ch_pos;
                }
                if (raw_malloc) {
                    PyMem_RawFree(bytes);
                }
                else {
                    PyMem_Free(bytes);
                }
                return _Py_CODEC_ENCODE_ERROR;
            }
            *p++ = (char)(ch & 0xff);
        }
        else if (ch < 0x10000) {
            *p++ = (char)(0xe0 | (ch >> 12));
            *p++ = (char)(0x80 | ((ch >> 6) & 0x3f));
            *p++ = (char)(0x80 | (ch & 0x3f));
        }
        else {  /* ch >= 0x10000 */
            assert(ch <= MAX_UNICODE);
            /* Encode UCS4 Unicode ordinals */
            *p++ = (char)(0xf0 | (ch >> 18));
            *p++ = (char)(0x80 | ((ch >> 12) & 0x3f));
            *p++ = (char)(0x80 | ((ch >> 6) & 0x3f));
            *p++ = (char)(0x80 | (ch & 0x3f));
        }
    }

    *p++ = '\0';  // trailing NUL byte
    size_t final_size = (p - bytes);
    assert(final_size >= 1);
    *output_length = final_size - 1;  // -1 for the trailing NUL byte

    char *result;
    if (raw_malloc) {
        result = PyMem_RawRealloc(bytes, final_size);
    }
    else {
        result = PyMem_Realloc(bytes, final_size);
    }
    if (result == NULL) {
        if (raw_malloc) {
            PyMem_RawFree(bytes);
        }
        else {
            PyMem_Free(bytes);
        }
        return _Py_CODEC_MEMORY_ERROR;
    }
    *str = result;
    return 0;
}


/* Encode through the existing representation without materializing an FSR. */
static PyBytesWriter *
unicode_encode_utf8_writer(PyObject *unicode,
                        _Py_error_handler error_handler,
                        const char *errors,
                        char **end)
{
    PyObject *error_handler_obj = NULL;
    PyObject *exc = NULL;
    PyObject *rep = NULL;
    unicode_scan reader;
    unicode_scan_init(&reader, unicode);
    Py_ssize_t size = PyUnicode_GET_LENGTH(unicode);
    const Py_ssize_t max_char_size = reader.kind == PyUnicode_1BYTE_KIND ? 2 :
                                    reader.kind == PyUnicode_2BYTE_KIND ? 3 : 4;

    assert(size >= 0);
    if (size > PY_SSIZE_T_MAX / max_char_size) {
        /* integer overflow */
        PyErr_NoMemory();
        *end = NULL;
        return NULL;
    }

    PyBytesWriter *writer = PyBytesWriter_Create(size * max_char_size);
    if (writer == NULL) {
        *end = NULL;
        return NULL;
    }
    /* next free byte in output buffer */
    char *p = PyBytesWriter_GetData(writer);

    Py_ssize_t i;                /* index into data of next input character */
    for (i = 0; i < size;) {
        unicode_scan replacement = reader;
        Py_UCS4 ch = unicode_scan_next(&reader, i++);
        if (!Py_UNICODE_IS_SURROGATE(ch)) {
            p = (char *)_PyUnicode_WriteUTF8Char((unsigned char *)p, ch);
        }
        else {
            Py_ssize_t startpos, endpos, newpos;
            Py_ssize_t k;
            if (error_handler == _Py_ERROR_UNKNOWN) {
                error_handler = _Py_GetErrorHandler(errors);
            }

            startpos = i-1;
            endpos = startpos+1;

            while (endpos < size) {
                unicode_scan next = reader;
                if (!Py_UNICODE_IS_SURROGATE(unicode_scan_next(&next, endpos))) {
                    break;
                }
                reader = next;
                endpos++;
            }

            /* Only overallocate the buffer if it's not the last write */
            writer->overallocate = (endpos < size);

            switch (error_handler)
            {
            case _Py_ERROR_REPLACE:
                memset(p, '?', endpos - startpos);
                p += (endpos - startpos);
                _Py_FALLTHROUGH;
            case _Py_ERROR_IGNORE:
                i += (endpos - startpos - 1);
                break;

            case _Py_ERROR_SURROGATEPASS:
                for (k=startpos; k<endpos; k++) {
                    ch = unicode_scan_next(&replacement, k);
                    *p++ = (char)(0xe0 | (ch >> 12));
                    *p++ = (char)(0x80 | ((ch >> 6) & 0x3f));
                    *p++ = (char)(0x80 | (ch & 0x3f));
                }
                i += (endpos - startpos - 1);
                break;

            case _Py_ERROR_BACKSLASHREPLACE:
                p = backslashreplace(writer, p,
                                     replacement, startpos, endpos);
                if (p == NULL)
                    goto error;
                i += (endpos - startpos - 1);
                break;

            case _Py_ERROR_XMLCHARREFREPLACE:
                p = xmlcharrefreplace(writer, p,
                                      replacement, startpos, endpos);
                if (p == NULL)
                    goto error;
                i += (endpos - startpos - 1);
                break;

            case _Py_ERROR_SURROGATEESCAPE:
                for (k=startpos; k<endpos; k++) {
                    ch = unicode_scan_next(&replacement, k);
                    if (!(0xDC80 <= ch && ch <= 0xDCFF))
                        break;
                    *p++ = (char)(ch & 0xff);
                }
                if (k >= endpos) {
                    i += (endpos - startpos - 1);
                    break;
                }
                startpos = k;
                assert(startpos < endpos);
                _Py_FALLTHROUGH;
            default:
                rep = unicode_encode_call_errorhandler(
                      errors, &error_handler_obj, "utf-8", "surrogates not allowed",
                      unicode, &exc, startpos, endpos, &newpos);
                if (!rep)
                    goto error;

                if (newpos < startpos) {
                    writer->overallocate = 1;
                    p = PyBytesWriter_GrowAndUpdatePointer(writer,
                                               max_char_size * (startpos - newpos),
                                               p);
                    if (p == NULL) {
                        goto error;
                    }
                }
                else {
                    /* Only overallocate the buffer if it's not the last write */
                    writer->overallocate = (newpos < size);

                    /* subtract preallocated bytes */
                    Py_ssize_t prealloc = max_char_size * (newpos - startpos);
                    p = PyBytesWriter_GrowAndUpdatePointer(writer, -prealloc, p);
                    if (p == NULL) {
                        goto error;
                    }
                }

                const char *rep_str;
                Py_ssize_t rep_len;
                if (PyBytes_Check(rep)) {
                    rep_str = PyBytes_AS_STRING(rep);
                    rep_len = PyBytes_GET_SIZE(rep);
                }
                else {
                    /* rep is unicode */
                    if (!PyUnicode_IS_ASCII(rep)) {
                        raise_encode_exception(&exc, "utf-8", unicode,
                                               startpos, endpos,
                                               "surrogates not allowed");
                        goto error;
                    }

                    rep_str = _PyUnicode_GetPrimaryUTF8(rep, NULL);
                    rep_len = PyUnicode_GET_LENGTH(rep);
                }

                p = PyBytesWriter_GrowAndUpdatePointer(writer, rep_len, p);
                if (p == NULL) {
                    goto error;
                }
                memcpy(p, rep_str, rep_len);
                p += rep_len;
                Py_CLEAR(rep);

                i = newpos;
            }

            if (i != endpos) {
                unicode_scan_seek(&reader, unicode, i);
            }

            /* If overallocation was disabled, ensure that it was the last
               write. Otherwise, we missed an optimization */
            assert(writer->overallocate || i == size);
        }
    }

    Py_XDECREF(error_handler_obj);
    Py_XDECREF(exc);
    *end = p;
    return writer;

 error:
    PyBytesWriter_Discard(writer);
    Py_XDECREF(rep);
    Py_XDECREF(error_handler_obj);
    Py_XDECREF(exc);
    *end = NULL;
    return NULL;
}


/* Primary internal function which creates utf8 encoded bytes objects.

   Allocation strategy:  if the string is short, convert into a stack buffer
   and allocate exactly as much space needed at the end.  Else allocate the
   maximum possible needed (4 result bytes per Unicode character), and return
   the excess memory at the end.
*/
static PyObject *
unicode_encode_utf8(PyObject *unicode, _Py_error_handler error_handler,
                    const char *errors)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }

    if (error_handler == _Py_ERROR_SURROGATEPASS ||
        (errors != NULL && strcmp(errors, "surrogatepass") == 0)) {
        Py_ssize_t size;
        const char *data = unicode_existing_utf8(unicode, &size);
        if (data != NULL) {
            return PyBytes_FromStringAndSize(data, size);
        }
    }

    if (PyUnicode_UTF8(unicode))
        return PyBytes_FromStringAndSize(PyUnicode_UTF8(unicode),
                                         PyUnicode_UTF8_LENGTH(unicode));

    char *end;
    PyBytesWriter *writer = unicode_encode_utf8_writer(unicode, error_handler,
                                                      errors, &end);

    if (writer == NULL) {
        PyBytesWriter_Discard(writer);
        return NULL;
    }
    return PyBytesWriter_FinishWithPointer(writer, end);
}

/* Create the UTF-8 copy of a FSR-primary string if it does not exist yet.
   Called with the object locked. */
static int
unicode_cache_utf8(PyObject *self)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    if (_PyUnicode_UTF8(self) != NULL) {
        return 0;
    }
    PyObject *copy = unicode_encode_fsr(PyUnicode_KIND(self),
                                        PyUnicode_DATA(self),
                                        PyUnicode_GET_LENGTH(self), 128);
    if (copy == NULL) {
        return -1;
    }
    PyUnicode_SET_UTF8_LENGTH(
        self, _PyCompactUnicodeObject_CAST(copy)->utf8_length);
    PyUnicode_SET_UTF8(self, unicode_utf8_data(copy));
    return 0;
}

const char *
_PyUnicode_AsSurrogatepassUTF8(PyObject *str, Py_ssize_t *size)
{
    if (!PyUnicode_IS_ASCII(str) &&
        !_PyASCIIObject_CAST(str)->state.utf8_storage &&
        _PyUnicode_UTF8(str) == NULL) {
        int err;
        Py_BEGIN_CRITICAL_SECTION(str);
        err = unicode_cache_utf8(str);
        Py_END_CRITICAL_SECTION();
        if (err < 0) {
            return NULL;
        }
    }
    return unicode_existing_utf8(str, size);
}

PyObject *
_PyUnicode_AsUTF8String(PyObject *unicode, const char *errors)
{
    return unicode_encode_utf8(unicode, _Py_ERROR_UNKNOWN, errors);
}


PyObject *
PyUnicode_AsUTF8String(PyObject *unicode)
{
    return _PyUnicode_AsUTF8String(unicode, NULL);
}

/* --- UTF-32 Codec ------------------------------------------------------- */

PyObject *
PyUnicode_DecodeUTF32(const char *s,
                      Py_ssize_t size,
                      const char *errors,
                      int *byteorder)
{
    return PyUnicode_DecodeUTF32Stateful(s, size, errors, byteorder, NULL);
}

PyObject *
PyUnicode_DecodeUTF32Stateful(const char *s,
                              Py_ssize_t size,
                              const char *errors,
                              int *byteorder,
                              Py_ssize_t *consumed)
{
    const char *starts = s;
    Py_ssize_t startinpos;
    Py_ssize_t endinpos;
    _PyUnicodeWriter writer;
    const unsigned char *q, *e;
    int le, bo = 0;       /* assume native ordering by default */
    const char *encoding;
    const char *errmsg = "";
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;

    q = (const unsigned char *)s;
    e = q + size;

    if (byteorder)
        bo = *byteorder;

    /* Check for BOM marks (U+FEFF) in the input and adjust current
       byte order setting accordingly. In native mode, the leading BOM
       mark is skipped, in all other modes, it is copied to the output
       stream as-is (giving a ZWNBSP character). */
    if (bo == 0 && size >= 4) {
        Py_UCS4 bom = ((unsigned int)q[3] << 24) | (q[2] << 16) | (q[1] << 8) | q[0];
        if (bom == 0x0000FEFF) {
            bo = -1;
            q += 4;
        }
        else if (bom == 0xFFFE0000) {
            bo = 1;
            q += 4;
        }
        if (byteorder)
            *byteorder = bo;
    }

    if (q == e) {
        if (consumed)
            *consumed = size;
        _Py_RETURN_UNICODE_EMPTY();
    }

#ifdef WORDS_BIGENDIAN
    le = bo < 0;
#else
    le = bo <= 0;
#endif
    encoding = le ? "utf-32-le" : "utf-32-be";

    _PyUnicodeWriter_Init(&writer);
    writer.min_length = (e - q + 3) / 4;
    writer.overallocate = 1;

    while (q < e) {
        /* Convert a run of valid code points directly: each of them is at
           most four bytes of UTF-8. */
        Py_ssize_t run = Py_MIN((e - q) / 4, 1024);
        if (run > 0) {
            if (_PyUnicodeWriter_PrepareUTF8(&writer, 4 * run) < 0)
                goto onError;
            unsigned char *start = (unsigned char *)_PyUnicodeWriter_UTF8Data(&writer);
            unsigned char *out = start;
            const unsigned char *first = q;
            for (; run > 0; run--, q += 4) {
                Py_UCS4 ch = le
                    ? ((unsigned int)q[3] << 24) | (q[2] << 16) | (q[1] << 8) | q[0]
                    : ((unsigned int)q[0] << 24) | (q[1] << 16) | (q[2] << 8) | q[3];
                if (ch > MAX_UNICODE || Py_UNICODE_IS_SURROGATE(ch)) {
                    break;
                }
                out = _PyUnicode_WriteUTF8Char(out, ch);
            }
            _PyUnicodeWriter_AdvanceUTF8(&writer, out - start, (q - first) / 4);
            if (run == 0) {
                continue;
            }
        }
        if (e - q < 4) {
            if (consumed)
                break;
            /* remaining bytes at the end? (size should be divisible by 4) */
            errmsg = "truncated data";
            startinpos = ((const char *)q) - starts;
            endinpos = ((const char *)e) - starts;
        }
        else {
            Py_UCS4 ch = le
                ? ((unsigned int)q[3] << 24) | (q[2] << 16) | (q[1] << 8) | q[0]
                : ((unsigned int)q[0] << 24) | (q[1] << 16) | (q[2] << 8) | q[3];
            errmsg = Py_UNICODE_IS_SURROGATE(ch)
                ? "code point in surrogate code point range(0xd800, 0xe000)"
                : "code point not in range(0x110000)";
            startinpos = ((const char *)q) - starts;
            endinpos = startinpos + 4;
        }

        /* The remaining input chars are ignored if the callback
           chooses to skip the input */
        if (unicode_decode_call_errorhandler_writer(
                errors, &errorHandler,
                encoding, errmsg,
                &starts, (const char **)&e, &startinpos, &endinpos, &exc, (const char **)&q,
                &writer))
            goto onError;
    }

    if (consumed)
        *consumed = (const char *)q-starts;

    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return _PyUnicodeWriter_Finish(&writer);

  onError:
    _PyUnicodeWriter_Dealloc(&writer);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return NULL;
}

/* Return the index of the first surrogate, or len. The UTF-8 reader
   consumes the surrogate before returning to the error handler. */
static Py_ssize_t
unicode_encode_utf32(unicode_scan *reader, Py_ssize_t pos, Py_ssize_t len,
                     uint32_t **outptr, int native_ordering)
{
    uint32_t *out = *outptr;
    if (reader->data != NULL && reader->kind == PyUnicode_1BYTE_KIND) {
        /* No surrogates; swapping bytes is a shift. */
        const Py_UCS1 *in = (const Py_UCS1 *)reader->data;
        for (; pos < len; pos++) {
            *out++ = native_ordering ? in[pos] : (uint32_t)in[pos] << 24;
        }
    }
    for (; pos < len; pos++) {
        Py_UCS4 ch = unicode_scan_next(reader, pos);
        if (Py_UNICODE_IS_SURROGATE(ch)) {
            break;
        }
        *out++ = native_ordering ? ch : _Py_bswap32(ch);
    }
    *outptr = out;
    return pos;
}

PyObject *
_PyUnicode_EncodeUTF32(PyObject *str,
                       const char *errors,
                       int byteorder)
{
    if (!PyUnicode_Check(str)) {
        PyErr_BadArgument();
        return NULL;
    }
    int kind = PyUnicode_KIND(str);
    unicode_scan reader;
    unicode_scan_init(&reader, str);
    Py_ssize_t len = PyUnicode_GET_LENGTH(str);

    if (len > PY_SSIZE_T_MAX / 4 - (byteorder == 0))
        return PyErr_NoMemory();
    Py_ssize_t nsize = len + (byteorder == 0);

#if PY_LITTLE_ENDIAN
    int native_ordering = byteorder <= 0;
#else
    int native_ordering = byteorder >= 0;
#endif

    if (kind == PyUnicode_1BYTE_KIND) {
        // gh-139156: Don't use PyBytesWriter API here since it has an overhead
        // on short strings
        PyObject *v = PyBytes_FromStringAndSize(NULL, nsize * 4);
        if (v == NULL) {
            return NULL;
        }

        /* output buffer is 4-bytes aligned */
        assert(_Py_IS_ALIGNED(PyBytes_AS_STRING(v), 4));
        uint32_t *out = (uint32_t *)PyBytes_AS_STRING(v);
        if (byteorder == 0) {
            *out++ = 0xFEFF;
        }
        if (len > 0) {
            (void)unicode_encode_utf32(&reader, 0, len, &out, native_ordering);
        }
        return v;
    }

    PyBytesWriter *writer = PyBytesWriter_Create(nsize * 4);
    if (writer == NULL) {
        return NULL;
    }

    /* output buffer is 4-bytes aligned */
    assert(_Py_IS_ALIGNED(PyBytesWriter_GetData(writer), 4));
    uint32_t *out = (uint32_t *)PyBytesWriter_GetData(writer);
    if (byteorder == 0) {
        *out++ = 0xFEFF;
    }
    if (len == 0) {
        return PyBytesWriter_Finish(writer);
    }

    const char *encoding;
    if (byteorder == -1)
        encoding = "utf-32-le";
    else if (byteorder == 1)
        encoding = "utf-32-be";
    else
        encoding = "utf-32";

    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;
    PyObject *rep = NULL;

    for (Py_ssize_t pos = 0; pos < len; ) {
        pos = unicode_encode_utf32(&reader, pos, len, &out, native_ordering);
        if (pos == len)
            break;

        Py_ssize_t newpos;
        rep = unicode_encode_call_errorhandler(
                errors, &errorHandler,
                encoding, "surrogates not allowed",
                str, &exc, pos, pos + 1, &newpos);
        if (!rep)
            goto error;

        Py_ssize_t repsize, moreunits;
        if (PyBytes_Check(rep)) {
            repsize = PyBytes_GET_SIZE(rep);
            if (repsize & 3) {
                raise_encode_exception(&exc, encoding,
                                       str, pos, pos + 1,
                                       "surrogates not allowed");
                goto error;
            }
            moreunits = repsize / 4;
        }
        else {
            assert(PyUnicode_Check(rep));
            moreunits = repsize = PyUnicode_GET_LENGTH(rep);
            if (!PyUnicode_IS_ASCII(rep)) {
                raise_encode_exception(&exc, encoding,
                                       str, pos, pos + 1,
                                       "surrogates not allowed");
                goto error;
            }
        }
        moreunits += pos - newpos;
        if (newpos != pos + 1) {
            unicode_scan_seek(&reader, str, newpos);
        }
        pos = newpos;

        /* four bytes are reserved for each surrogate */
        if (moreunits > 0) {
            out = PyBytesWriter_GrowAndUpdatePointer(writer, 4 * moreunits, out);
            if (out == NULL) {
                goto error;
            }
        }

        if (PyBytes_Check(rep)) {
            memcpy(out, PyBytes_AS_STRING(rep), repsize);
            out += repsize / 4;
        }
        else {
            /* rep is unicode */
            assert(PyUnicode_IS_ASCII(rep));
            unicode_scan rep_reader;
            unicode_scan_init(&rep_reader, rep);
            (void)unicode_encode_utf32(&rep_reader, 0, repsize,
                                       &out, native_ordering);
        }

        Py_CLEAR(rep);
    }

    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);

    /* Cut back to size actually needed. This is necessary for, for example,
       encoding of a string containing isolated surrogates and the 'ignore'
       handler is used. */
    return PyBytesWriter_FinishWithPointer(writer, out);

  error:
    Py_XDECREF(rep);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    PyBytesWriter_Discard(writer);
    return NULL;
}

PyObject *
PyUnicode_AsUTF32String(PyObject *unicode)
{
    return _PyUnicode_EncodeUTF32(unicode, NULL, 0);
}

/* --- UTF-16 Codec ------------------------------------------------------- */

PyObject *
PyUnicode_DecodeUTF16(const char *s,
                      Py_ssize_t size,
                      const char *errors,
                      int *byteorder)
{
    return PyUnicode_DecodeUTF16Stateful(s, size, errors, byteorder, NULL);
}

PyObject *
PyUnicode_DecodeUTF16Stateful(const char *s,
                              Py_ssize_t size,
                              const char *errors,
                              int *byteorder,
                              Py_ssize_t *consumed)
{
    const char *starts = s;
    Py_ssize_t startinpos;
    Py_ssize_t endinpos;
    _PyUnicodeWriter writer;
    const unsigned char *q, *e;
    int bo = 0;       /* assume native ordering by default */
    int native_ordering;
    const char *errmsg = "";
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;
    const char *encoding;

    q = (const unsigned char *)s;
    e = q + size;

    if (byteorder)
        bo = *byteorder;

    /* Check for BOM marks (U+FEFF) in the input and adjust current
       byte order setting accordingly. In native mode, the leading BOM
       mark is skipped, in all other modes, it is copied to the output
       stream as-is (giving a ZWNBSP character). */
    if (bo == 0 && size >= 2) {
        const Py_UCS4 bom = (q[1] << 8) | q[0];
        if (bom == 0xFEFF) {
            q += 2;
            bo = -1;
        }
        else if (bom == 0xFFFE) {
            q += 2;
            bo = 1;
        }
        if (byteorder)
            *byteorder = bo;
    }

    if (q == e) {
        if (consumed)
            *consumed = size;
        _Py_RETURN_UNICODE_EMPTY();
    }

#if PY_LITTLE_ENDIAN
    native_ordering = bo <= 0;
    encoding = bo <= 0 ? "utf-16-le" : "utf-16-be";
#else
    native_ordering = bo >= 0;
    encoding = bo >= 0 ? "utf-16-be" : "utf-16-le";
#endif

    /* Note: size will always be longer than the resulting Unicode
       character count normally.  Error handler will take care of
       resizing when needed. */
    _PyUnicodeWriter_Init(&writer);
    writer.min_length = (e - q + 1) / 2;
    writer.overallocate = 1;

    while (1) {
        Py_UCS4 ch = 0;
#if PY_LITTLE_ENDIAN
        int le = native_ordering;
#else
        int le = !native_ordering;
#endif
        /* Convert a run of code units that are not surrogates directly:
           each of them is at most three bytes of UTF-8. */
        Py_ssize_t run = Py_MIN((e - q) / 2, 1024);
        if (run > 0) {
            if (_PyUnicodeWriter_PrepareUTF8(&writer, 3 * run) < 0)
                goto onError;
            unsigned char *start = (unsigned char *)_PyUnicodeWriter_UTF8Data(&writer);
            unsigned char *out = start;
            Py_ssize_t count = 0;
            for (; run > 0; run--, q += 2) {
                ch = le ? q[0] | (q[1] << 8) : (q[0] << 8) | q[1];
                if (Py_UNICODE_IS_SURROGATE(ch)) {
                    if (!Py_UNICODE_IS_HIGH_SURROGATE(ch) || run < 2) {
                        break;
                    }
                    Py_UCS4 low = le ? q[2] | (q[3] << 8) : (q[2] << 8) | q[3];
                    if (!Py_UNICODE_IS_LOW_SURROGATE(low)) {
                        break;
                    }
                    ch = Py_UNICODE_JOIN_SURROGATES(ch, low);
                    run--;
                    q += 2;
                }
                out = _PyUnicode_WriteUTF8Char(out, ch);
                count++;
            }
            _PyUnicodeWriter_AdvanceUTF8(&writer, out - start, count);
            if (run == 0) {
                continue;
            }
        }
        ch = 0;
        if (e - q >= 2) {
            ch = le ? q[0] | (q[1] << 8) : (q[0] << 8) | q[1];
            q += 2;
            if (Py_UNICODE_IS_LOW_SURROGATE(ch)) {
                ch = 2;
            }
            else if (e - q < 2) {
                ch = 1;
            }
            else {
                Py_UCS4 low = le ? q[0] | (q[1] << 8) : (q[0] << 8) | q[1];
                q += 2;
                ch = Py_UNICODE_IS_LOW_SURROGATE(low)
                    ? Py_UNICODE_JOIN_SURROGATES(ch, low) : 3;
            }
        }

        switch (ch)
        {
        case 0:
            /* remaining byte at the end? (size should be even) */
            if (q == e || consumed)
                goto End;
            errmsg = "truncated data";
            startinpos = ((const char *)q) - starts;
            endinpos = ((const char *)e) - starts;
            break;
            /* The remaining input chars are ignored if the callback
               chooses to skip the input */
        case 1:
            q -= 2;
            if (consumed)
                goto End;
            errmsg = "unexpected end of data";
            startinpos = ((const char *)q) - starts;
            endinpos = ((const char *)e) - starts;
            break;
        case 2:
            errmsg = "illegal encoding";
            startinpos = ((const char *)q) - 2 - starts;
            endinpos = startinpos + 2;
            break;
        case 3:
            errmsg = "illegal UTF-16 surrogate";
            startinpos = ((const char *)q) - 4 - starts;
            endinpos = startinpos + 2;
            break;
        default:
            if (_PyUnicodeWriter_WriteCharInline(&writer, ch) < 0)
                goto onError;
            continue;
        }

        if (unicode_decode_call_errorhandler_writer(
                errors,
                &errorHandler,
                encoding, errmsg,
                &starts,
                (const char **)&e,
                &startinpos,
                &endinpos,
                &exc,
                (const char **)&q,
                &writer))
            goto onError;
    }

End:
    if (consumed)
        *consumed = (const char *)q-starts;

    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return _PyUnicodeWriter_Finish(&writer);

  onError:
    _PyUnicodeWriter_Dealloc(&writer);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return NULL;
}

/* Like unicode_encode_utf32(), but emit surrogate pairs for non-BMP input. */
static Py_ssize_t
unicode_encode_utf16(unicode_scan *reader, Py_ssize_t pos, Py_ssize_t len,
                     unsigned short **outptr, int native_ordering)
{
    unsigned short *out = *outptr;
    if (reader->data != NULL && reader->kind == PyUnicode_1BYTE_KIND) {
        const Py_UCS1 *in = (const Py_UCS1 *)reader->data;
        for (; pos < len; pos++) {
            *out++ = native_ordering ? in[pos] : in[pos] << 8;
        }
    }
    for (; pos < len; pos++) {
        Py_UCS4 ch = unicode_scan_next(reader, pos);
        if (Py_UNICODE_IS_SURROGATE(ch)) {
            break;
        }
        if (ch >= 0x10000) {
            unsigned short high = Py_UNICODE_HIGH_SURROGATE(ch);
            *out++ = native_ordering ? high : _Py_bswap16(high);
            ch = Py_UNICODE_LOW_SURROGATE(ch);
        }
        *out++ = native_ordering ? ch : _Py_bswap16(ch);
    }
    *outptr = out;
    return pos;
}

PyObject *
_PyUnicode_EncodeUTF16(PyObject *str,
                       const char *errors,
                       int byteorder)
{
    if (!PyUnicode_Check(str)) {
        PyErr_BadArgument();
        return NULL;
    }
    int kind = PyUnicode_KIND(str);
    unicode_scan reader;
    unicode_scan_init(&reader, str);
    Py_ssize_t len = PyUnicode_GET_LENGTH(str);

    Py_ssize_t pairs = 0;
    if (kind == PyUnicode_4BYTE_KIND) {
        unicode_scan count = reader;
        for (Py_ssize_t i = 0; i < len; i++) {
            pairs += unicode_scan_next(&count, i) >= 0x10000;
        }
    }
    if (len > PY_SSIZE_T_MAX / 2 - pairs - (byteorder == 0)) {
        return PyErr_NoMemory();
    }
    Py_ssize_t nsize = len + pairs + (byteorder == 0);

#if PY_BIG_ENDIAN
    int native_ordering = byteorder >= 0;
#else
    int native_ordering = byteorder <= 0;
#endif

    if (kind == PyUnicode_1BYTE_KIND) {
        // gh-139156: Don't use PyBytesWriter API here since it has an overhead
        // on short strings
        PyObject *v = PyBytes_FromStringAndSize(NULL, nsize * 2);
        if (v == NULL) {
            return NULL;
        }

        /* output buffer is 2-bytes aligned */
        assert(_Py_IS_ALIGNED(PyBytes_AS_STRING(v), 2));
        unsigned short *out = (unsigned short *)PyBytes_AS_STRING(v);
        if (byteorder == 0) {
            *out++ = 0xFEFF;
        }
        if (len > 0) {
            (void)unicode_encode_utf16(&reader, 0, len, &out, native_ordering);
        }
        return v;
    }

    PyBytesWriter *writer = PyBytesWriter_Create(nsize * 2);
    if (writer == NULL) {
        return NULL;
    }

    /* output buffer is 2-bytes aligned */
    assert(_Py_IS_ALIGNED(PyBytesWriter_GetData(writer), 2));
    unsigned short *out = PyBytesWriter_GetData(writer);
    if (byteorder == 0) {
        *out++ = 0xFEFF;
    }
    if (len == 0) {
        return PyBytesWriter_Finish(writer);
    }

    const char *encoding;
    if (byteorder < 0) {
        encoding = "utf-16-le";
    }
    else if (byteorder > 0) {
        encoding = "utf-16-be";
    }
    else {
        encoding = "utf-16";
    }

    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;
    PyObject *rep = NULL;

    for (Py_ssize_t pos = 0; pos < len; ) {
        pos = unicode_encode_utf16(&reader, pos, len, &out, native_ordering);
        if (pos == len)
            break;

        Py_ssize_t newpos;
        rep = unicode_encode_call_errorhandler(
                errors, &errorHandler,
                encoding, "surrogates not allowed",
                str, &exc, pos, pos + 1, &newpos);
        if (!rep)
            goto error;

        Py_ssize_t repsize, moreunits;
        if (PyBytes_Check(rep)) {
            repsize = PyBytes_GET_SIZE(rep);
            if (repsize & 1) {
                raise_encode_exception(&exc, encoding,
                                       str, pos, pos + 1,
                                       "surrogates not allowed");
                goto error;
            }
            moreunits = repsize / 2;
        }
        else {
            assert(PyUnicode_Check(rep));
            moreunits = repsize = PyUnicode_GET_LENGTH(rep);
            if (!PyUnicode_IS_ASCII(rep)) {
                raise_encode_exception(&exc, encoding,
                                       str, pos, pos + 1,
                                       "surrogates not allowed");
                goto error;
            }
        }
        moreunits += pos - newpos;
        if (newpos != pos + 1) {
            unicode_scan_seek(&reader, str, newpos);
        }
        if (pairs && newpos < pos) {
            /* Re-encoding non-BMP characters needs both surrogate units. */
            unicode_scan count = reader;
            for (Py_ssize_t i = newpos; i < pos; i++) {
                moreunits += unicode_scan_next(&count, i) >= 0x10000;
            }
        }
        pos = newpos;

        /* two bytes are reserved for each surrogate */
        if (moreunits > 0) {
            out = PyBytesWriter_GrowAndUpdatePointer(writer, 2 * moreunits, out);
            if (out == NULL) {
                goto error;
            }
        }

        if (PyBytes_Check(rep)) {
            memcpy(out, PyBytes_AS_STRING(rep), repsize);
            out += repsize / 2;
        } else {
            /* rep is unicode */
            assert(PyUnicode_IS_ASCII(rep));
            unicode_scan rep_reader;
            unicode_scan_init(&rep_reader, rep);
            (void)unicode_encode_utf16(&rep_reader, 0, repsize,
                                       &out, native_ordering);
        }

        Py_CLEAR(rep);
    }

    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);

    /* Cut back to size actually needed. This is necessary for, for example,
    encoding of a string containing isolated surrogates and the 'ignore' handler
    is used. */
    return PyBytesWriter_FinishWithPointer(writer, out);

  error:
    Py_XDECREF(rep);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    PyBytesWriter_Discard(writer);
    return NULL;
}

PyObject *
PyUnicode_AsUTF16String(PyObject *unicode)
{
    return _PyUnicode_EncodeUTF16(unicode, NULL, 0);
}

_PyUnicode_Name_CAPI *
_PyUnicode_GetNameCAPI(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyUnicode_Name_CAPI *ucnhash_capi;

    ucnhash_capi = _Py_atomic_load_ptr(&interp->unicode.ucnhash_capi);
    if (ucnhash_capi == NULL) {
        ucnhash_capi = (_PyUnicode_Name_CAPI *)PyCapsule_Import(
                PyUnicodeData_CAPSULE_NAME, 1);

        // It's fine if we overwrite the value here. It's always the same value.
        _Py_atomic_store_ptr(&interp->unicode.ucnhash_capi, ucnhash_capi);
    }
    return ucnhash_capi;
}

/* --- Unicode Escape Codec ----------------------------------------------- */

PyObject *
_PyUnicode_DecodeUnicodeEscapeInternal2(const char *s,
                               Py_ssize_t size,
                               const char *errors,
                               Py_ssize_t *consumed,
                               int *first_invalid_escape_char,
                               const char **first_invalid_escape_ptr)
{
    const char *starts = s;
    const char *initial_starts = starts;
    _PyUnicodeWriter writer;
    const char *end;
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;
    _PyUnicode_Name_CAPI *ucnhash_capi;

    // so we can remember if we've seen an invalid escape char or not
    *first_invalid_escape_char = -1;
    *first_invalid_escape_ptr = NULL;

    if (size == 0) {
        if (consumed) {
            *consumed = 0;
        }
        _Py_RETURN_UNICODE_EMPTY();
    }
    /* Escaped strings will always be longer than the resulting
       Unicode string, so we start with size here and then reduce the
       length after conversion to the true value.
       (but if the error callback returns a long replacement string
       we'll have to allocate more space) */
    _PyUnicodeWriter_Init(&writer);
    writer.min_length = size;
    if (_PyUnicodeWriter_PrepareUTF8(&writer, size) < 0) {
        goto onError;
    }

    end = s + size;
    while (s < end) {
        unsigned char c = (unsigned char) *s++;
        Py_UCS4 ch;
        int count;
        const char *message;

#define WRITE_ASCII_CHAR(ch)                                                  \
            do {                                                              \
                assert(ch <= 127);                                            \
                WRITE_CHAR(ch);                                               \
            } while(0)

#define WRITE_CHAR(ch)                                                        \
            do {                                                              \
                if (_PyUnicodeWriter_WriteCharInline(&writer, ch) < 0) {      \
                    goto onError;                                             \
                }                                                             \
            } while(0)

        /* Non-escape characters are interpreted as Unicode ordinals */
        if (c != '\\') {
            WRITE_CHAR(c);
            continue;
        }

        Py_ssize_t startinpos = s - starts - 1;
        /* \ - Escapes */
        if (s >= end) {
            message = "\\ at end of string";
            goto incomplete;
        }
        c = (unsigned char) *s++;

        switch (c) {

            /* \x escapes */
        case '\n': continue;
        case '\\': WRITE_ASCII_CHAR('\\'); continue;
        case '\'': WRITE_ASCII_CHAR('\''); continue;
        case '\"': WRITE_ASCII_CHAR('\"'); continue;
        case 'b': WRITE_ASCII_CHAR('\b'); continue;
        /* FF */
        case 'f': WRITE_ASCII_CHAR('\014'); continue;
        case 't': WRITE_ASCII_CHAR('\t'); continue;
        case 'n': WRITE_ASCII_CHAR('\n'); continue;
        case 'r': WRITE_ASCII_CHAR('\r'); continue;
        /* VT */
        case 'v': WRITE_ASCII_CHAR('\013'); continue;
        /* BEL, not classic C */
        case 'a': WRITE_ASCII_CHAR('\007'); continue;

            /* \OOO (octal) escapes */
        case '0': case '1': case '2': case '3':
        case '4': case '5': case '6': case '7':
            ch = c - '0';
            if (s < end && '0' <= *s && *s <= '7') {
                ch = (ch<<3) + *s++ - '0';
                if (s < end && '0' <= *s && *s <= '7') {
                    ch = (ch<<3) + *s++ - '0';
                }
            }
            if (ch > 0377) {
                if (*first_invalid_escape_char == -1) {
                    *first_invalid_escape_char = ch;
                    if (starts == initial_starts) {
                        /* Back up 3 chars, since we've already incremented s. */
                        *first_invalid_escape_ptr = s - 3;
                    }
                }
            }
            WRITE_CHAR(ch);
            continue;

            /* hex escapes */
            /* \xXX */
        case 'x':
            count = 2;
            message = "truncated \\xXX escape";
            goto hexescape;

            /* \uXXXX */
        case 'u':
            count = 4;
            message = "truncated \\uXXXX escape";
            goto hexescape;

            /* \UXXXXXXXX */
        case 'U':
            count = 8;
            message = "truncated \\UXXXXXXXX escape";
        hexescape:
            for (ch = 0; count; ++s, --count) {
                if (s >= end) {
                    goto incomplete;
                }
                c = (unsigned char)*s;
                ch <<= 4;
                if (c >= '0' && c <= '9') {
                    ch += c - '0';
                }
                else if (c >= 'a' && c <= 'f') {
                    ch += c - ('a' - 10);
                }
                else if (c >= 'A' && c <= 'F') {
                    ch += c - ('A' - 10);
                }
                else {
                    goto error;
                }
            }

            /* when we get here, ch is a 32-bit unicode character */
            if (ch > MAX_UNICODE) {
                message = "illegal Unicode character";
                goto error;
            }

            WRITE_CHAR(ch);
            continue;

            /* \N{name} */
        case 'N':
            ucnhash_capi = _PyUnicode_GetNameCAPI();
            if (ucnhash_capi == NULL) {
                PyErr_SetString(
                        PyExc_UnicodeError,
                        "\\N escapes not supported (can't load unicodedata module)"
                );
                goto onError;
            }

            message = "malformed \\N character escape";
            if (s >= end) {
                goto incomplete;
            }
            if (*s == '{') {
                const char *start = ++s;
                size_t namelen;
                /* look for the closing brace */
                while (s < end && *s != '}')
                    s++;
                if (s >= end) {
                    goto incomplete;
                }
                namelen = s - start;
                if (namelen) {
                    /* found a name.  look it up in the unicode database */
                    s++;
                    ch = 0xffffffff; /* in case 'getcode' messes up */
                    if (namelen <= INT_MAX &&
                        ucnhash_capi->getcode(start, (int)namelen,
                                              &ch, 0)) {
                        assert(ch <= MAX_UNICODE);
                        WRITE_CHAR(ch);
                        continue;
                    }
                    message = "unknown Unicode character name";
                }
            }
            goto error;

        default:
            if (*first_invalid_escape_char == -1) {
                *first_invalid_escape_char = c;
                if (starts == initial_starts) {
                    /* Back up one char, since we've already incremented s. */
                    *first_invalid_escape_ptr = s - 1;
                }
            }
            WRITE_ASCII_CHAR('\\');
            WRITE_CHAR(c);
            continue;
        }

      incomplete:
        if (consumed) {
            *consumed = startinpos;
            break;
        }
      error:;
        Py_ssize_t endinpos = s-starts;
        writer.min_length = end - s + writer.pos;
        if (unicode_decode_call_errorhandler_writer(
                errors, &errorHandler,
                "unicodeescape", message,
                &starts, &end, &startinpos, &endinpos, &exc, &s,
                &writer)) {
            goto onError;
        }

#undef WRITE_ASCII_CHAR
#undef WRITE_CHAR
    }

    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return _PyUnicodeWriter_Finish(&writer);

  onError:
    _PyUnicodeWriter_Dealloc(&writer);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return NULL;
}

PyObject *
_PyUnicode_DecodeUnicodeEscapeStateful(const char *s,
                              Py_ssize_t size,
                              const char *errors,
                              Py_ssize_t *consumed)
{
    int first_invalid_escape_char;
    const char *first_invalid_escape_ptr;
    PyObject *result = _PyUnicode_DecodeUnicodeEscapeInternal2(s, size, errors,
                                                      consumed,
                                                      &first_invalid_escape_char,
                                                      &first_invalid_escape_ptr);
    if (result == NULL)
        return NULL;
    if (first_invalid_escape_char != -1) {
        if (first_invalid_escape_char > 0xff) {
            if (PyErr_WarnFormat(PyExc_DeprecationWarning, 1,
                                 "\"\\%o\" is an invalid octal escape sequence. "
                                 "Such sequences will not work in the future. ",
                                 first_invalid_escape_char) < 0)
            {
                Py_DECREF(result);
                return NULL;
            }
        }
        else {
            if (PyErr_WarnFormat(PyExc_DeprecationWarning, 1,
                                 "\"\\%c\" is an invalid escape sequence. "
                                 "Such sequences will not work in the future. ",
                                 first_invalid_escape_char) < 0)
            {
                Py_DECREF(result);
                return NULL;
            }
        }
    }
    return result;
}

PyObject *
PyUnicode_DecodeUnicodeEscape(const char *s,
                              Py_ssize_t size,
                              const char *errors)
{
    return _PyUnicode_DecodeUnicodeEscapeStateful(s, size, errors, NULL);
}

/* Return a Unicode-Escape string version of the Unicode object. */

PyObject *
PyUnicode_AsUnicodeEscapeString(PyObject *unicode)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }

    Py_ssize_t len = PyUnicode_GET_LENGTH(unicode);
    if (len == 0) {
        return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);
    }
    int kind = PyUnicode_KIND(unicode);
    unicode_scan reader;
    unicode_scan_init(&reader, unicode);

    /* Initial allocation is based on the longest-possible character
     * escape.
     *
     * For UCS1 strings it's '\xxx', 4 bytes per source character.
     * For UCS2 strings it's '\uxxxx', 6 bytes per source character.
     * For UCS4 strings it's '\U00xxxxxx', 10 bytes per source character. */
    Py_ssize_t expandsize = kind * 2 + 2;
    if (len > PY_SSIZE_T_MAX / expandsize) {
        return PyErr_NoMemory();
    }

    PyBytesWriter *writer = PyBytesWriter_Create(expandsize * len);
    if (writer == NULL) {
        return NULL;
    }
    char *p = PyBytesWriter_GetData(writer);

    for (Py_ssize_t i = 0; i < len; i++) {
        Py_UCS4 ch = unicode_scan_next(&reader, i);

        /* U+0000-U+00ff range */
        if (ch < 0x100) {
            if (ch >= ' ' && ch < 127) {
                if (ch != '\\') {
                    /* Copy printable US ASCII as-is */
                    *p++ = (char) ch;
                }
                /* Escape backslashes */
                else {
                    *p++ = '\\';
                    *p++ = '\\';
                }
            }

            /* Map special whitespace to '\t', \n', '\r' */
            else if (ch == '\t') {
                *p++ = '\\';
                *p++ = 't';
            }
            else if (ch == '\n') {
                *p++ = '\\';
                *p++ = 'n';
            }
            else if (ch == '\r') {
                *p++ = '\\';
                *p++ = 'r';
            }

            /* Map non-printable US ASCII and 8-bit characters to '\xHH' */
            else {
                *p++ = '\\';
                *p++ = 'x';
                *p++ = Py_hexdigits[(ch >> 4) & 0x000F];
                *p++ = Py_hexdigits[ch & 0x000F];
            }
        }
        /* U+0100-U+ffff range: Map 16-bit characters to '\uHHHH' */
        else if (ch < 0x10000) {
            *p++ = '\\';
            *p++ = 'u';
            *p++ = Py_hexdigits[(ch >> 12) & 0x000F];
            *p++ = Py_hexdigits[(ch >> 8) & 0x000F];
            *p++ = Py_hexdigits[(ch >> 4) & 0x000F];
            *p++ = Py_hexdigits[ch & 0x000F];
        }
        /* U+010000-U+10ffff range: Map 21-bit characters to '\U00HHHHHH' */
        else {

            /* Make sure that the first two digits are zero */
            assert(ch <= MAX_UNICODE && MAX_UNICODE <= 0x10ffff);
            *p++ = '\\';
            *p++ = 'U';
            *p++ = '0';
            *p++ = '0';
            *p++ = Py_hexdigits[(ch >> 20) & 0x0000000F];
            *p++ = Py_hexdigits[(ch >> 16) & 0x0000000F];
            *p++ = Py_hexdigits[(ch >> 12) & 0x0000000F];
            *p++ = Py_hexdigits[(ch >> 8) & 0x0000000F];
            *p++ = Py_hexdigits[(ch >> 4) & 0x0000000F];
            *p++ = Py_hexdigits[ch & 0x0000000F];
        }
    }

    return PyBytesWriter_FinishWithPointer(writer, p);
}

/* --- Raw Unicode Escape Codec ------------------------------------------- */

PyObject *
_PyUnicode_DecodeRawUnicodeEscapeStateful(const char *s,
                                          Py_ssize_t size,
                                          const char *errors,
                                          Py_ssize_t *consumed)
{
    const char *starts = s;
    _PyUnicodeWriter writer;
    const char *end;
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;

    if (size == 0) {
        if (consumed) {
            *consumed = 0;
        }
        _Py_RETURN_UNICODE_EMPTY();
    }

    /* Escaped strings will always be longer than the resulting
       Unicode string, so we start with size here and then reduce the
       length after conversion to the true value. (But decoding error
       handler might have to resize the string) */
    _PyUnicodeWriter_Init(&writer);
    writer.min_length = size;
    if (_PyUnicodeWriter_PrepareUTF8(&writer, size) < 0) {
        goto onError;
    }

    end = s + size;
    while (s < end) {
        unsigned char c = (unsigned char) *s++;
        Py_UCS4 ch;
        int count;
        const char *message;

#define WRITE_CHAR(ch)                                                        \
            do {                                                              \
                if (_PyUnicodeWriter_WriteCharInline(&writer, ch) < 0) {      \
                    goto onError;                                             \
                }                                                             \
            } while(0)

        /* Non-escape characters are interpreted as Unicode ordinals */
        if (c != '\\' || (s >= end && !consumed)) {
            WRITE_CHAR(c);
            continue;
        }

        Py_ssize_t startinpos = s - starts - 1;
        /* \ - Escapes */
        if (s >= end) {
            assert(consumed);
            // Set message to silent compiler warning.
            // Actually it is never used.
            message = "\\ at end of string";
            goto incomplete;
        }

        c = (unsigned char) *s++;
        if (c == 'u') {
            count = 4;
            message = "truncated \\uXXXX escape";
        }
        else if (c == 'U') {
            count = 8;
            message = "truncated \\UXXXXXXXX escape";
        }
        else {
                WRITE_CHAR('\\');
            WRITE_CHAR(c);
            continue;
        }

        /* \uHHHH with 4 hex digits, \U00HHHHHH with 8 */
        for (ch = 0; count; ++s, --count) {
            if (s >= end) {
                goto incomplete;
            }
            c = (unsigned char)*s;
            ch <<= 4;
            if (c >= '0' && c <= '9') {
                ch += c - '0';
            }
            else if (c >= 'a' && c <= 'f') {
                ch += c - ('a' - 10);
            }
            else if (c >= 'A' && c <= 'F') {
                ch += c - ('A' - 10);
            }
            else {
                goto error;
            }
        }
        if (ch > MAX_UNICODE) {
            message = "\\Uxxxxxxxx out of range";
            goto error;
        }
        WRITE_CHAR(ch);
        continue;

      incomplete:
        if (consumed) {
            *consumed = startinpos;
            break;
        }
      error:;
        Py_ssize_t endinpos = s-starts;
        writer.min_length = end - s + writer.pos;
        if (unicode_decode_call_errorhandler_writer(
                errors, &errorHandler,
                "rawunicodeescape", message,
                &starts, &end, &startinpos, &endinpos, &exc, &s,
                &writer)) {
            goto onError;
        }

#undef WRITE_CHAR
    }
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return _PyUnicodeWriter_Finish(&writer);

  onError:
    _PyUnicodeWriter_Dealloc(&writer);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return NULL;
}

PyObject *
PyUnicode_DecodeRawUnicodeEscape(const char *s,
                                 Py_ssize_t size,
                                 const char *errors)
{
    return _PyUnicode_DecodeRawUnicodeEscapeStateful(s, size, errors, NULL);
}


PyObject *
PyUnicode_AsRawUnicodeEscapeString(PyObject *unicode)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }
    int kind = PyUnicode_KIND(unicode);
    unicode_scan reader;
    unicode_scan_init(&reader, unicode);
    Py_ssize_t len = PyUnicode_GET_LENGTH(unicode);
    if (len == 0) {
        return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);
    }
    if (kind == PyUnicode_1BYTE_KIND && reader.data != NULL) {
        return PyBytes_FromStringAndSize(reader.data, len);
    }

    /* 4 byte characters can take up 10 bytes, 2 byte characters can take up 6
       bytes, and 1 byte characters 4. */
    Py_ssize_t expandsize = kind * 2 + 2;
    if (len > PY_SSIZE_T_MAX / expandsize) {
        return PyErr_NoMemory();
    }

    PyBytesWriter *writer = PyBytesWriter_Create(expandsize * len);
    if (writer == NULL) {
        return NULL;
    }
    char *p = PyBytesWriter_GetData(writer);

    for (Py_ssize_t pos = 0; pos < len; pos++) {
        Py_UCS4 ch = unicode_scan_next(&reader, pos);

        /* U+0000-U+00ff range: Copy 8-bit characters as-is */
        if (ch < 0x100) {
            *p++ = (char) ch;
        }
        /* U+0100-U+ffff range: Map 16-bit characters to '\uHHHH' */
        else if (ch < 0x10000) {
            *p++ = '\\';
            *p++ = 'u';
            *p++ = Py_hexdigits[(ch >> 12) & 0xf];
            *p++ = Py_hexdigits[(ch >> 8) & 0xf];
            *p++ = Py_hexdigits[(ch >> 4) & 0xf];
            *p++ = Py_hexdigits[ch & 15];
        }
        /* U+010000-U+10ffff range: Map 32-bit characters to '\U00HHHHHH' */
        else {
            assert(ch <= MAX_UNICODE && MAX_UNICODE <= 0x10ffff);
            *p++ = '\\';
            *p++ = 'U';
            *p++ = '0';
            *p++ = '0';
            *p++ = Py_hexdigits[(ch >> 20) & 0xf];
            *p++ = Py_hexdigits[(ch >> 16) & 0xf];
            *p++ = Py_hexdigits[(ch >> 12) & 0xf];
            *p++ = Py_hexdigits[(ch >> 8) & 0xf];
            *p++ = Py_hexdigits[(ch >> 4) & 0xf];
            *p++ = Py_hexdigits[ch & 15];
        }
    }

    return PyBytesWriter_FinishWithPointer(writer, p);
}

/* --- Latin-1 Codec ------------------------------------------------------ */

/* Words of ASCII are copied, and every other character is two bytes of
   UTF-8. */
static PyObject *
unicode_utf8_as_latin1(PyObject *unicode)
{
    Py_ssize_t size;
    const unsigned char *s = (const unsigned char *)
        _PyUnicode_GetPrimaryUTF8(unicode, &size);
    const unsigned char *end = s + size;
    PyObject *result = PyBytes_FromStringAndSize(
        NULL, PyUnicode_GET_LENGTH(unicode));
    if (result == NULL) {
        return NULL;
    }
    char *out = PyBytes_AS_STRING(result);
    while (s < end) {
        const unsigned char *stop = end;
        if (end - s >= SIZEOF_SIZE_T) {
            size_t word;
            memcpy(&word, s, sizeof(word));
            if (!(word & ASCII_CHAR_MASK)) {
                memcpy(out, &word, sizeof(word));
                s += SIZEOF_SIZE_T;
                out += SIZEOF_SIZE_T;
                continue;
            }
            stop = s + SIZEOF_SIZE_T;
        }
        while (s < stop) {
            unsigned char ch = *s++;
            if (ch >= 0x80) {
                ch = (unsigned char)((ch << 6) | (*s++ & 0x3f));
            }
            *out++ = (char)ch;
        }
    }
    return result;
}

PyObject *
PyUnicode_DecodeLatin1(const char *s,
                       Py_ssize_t size,
                       const char *errors)
{
    /* Latin-1 is equivalent to the first 256 ordinals in Unicode. */
    return _PyUnicode_FromUCS1((const unsigned char*)s, size);
}

/* create or adjust a UnicodeEncodeError */
static void
make_encode_exception(PyObject **exceptionObject,
                      const char *encoding,
                      PyObject *unicode,
                      Py_ssize_t startpos, Py_ssize_t endpos,
                      const char *reason)
{
    if (*exceptionObject == NULL) {
        *exceptionObject = PyObject_CallFunction(
            PyExc_UnicodeEncodeError, "sOnns",
            encoding, unicode, startpos, endpos, reason);
    }
    else {
        if (PyUnicodeEncodeError_SetStart(*exceptionObject, startpos))
            goto onError;
        if (PyUnicodeEncodeError_SetEnd(*exceptionObject, endpos))
            goto onError;
        if (PyUnicodeEncodeError_SetReason(*exceptionObject, reason))
            goto onError;
        return;
      onError:
        Py_CLEAR(*exceptionObject);
    }
}

/* raises a UnicodeEncodeError */
static void
raise_encode_exception(PyObject **exceptionObject,
                       const char *encoding,
                       PyObject *unicode,
                       Py_ssize_t startpos, Py_ssize_t endpos,
                       const char *reason)
{
    make_encode_exception(exceptionObject,
                          encoding, unicode, startpos, endpos, reason);
    if (*exceptionObject != NULL)
        PyCodec_StrictErrors(*exceptionObject);
}

/* error handling callback helper:
   build arguments, call the callback and check the arguments,
   put the result into newpos and return the replacement string, which
   has to be freed by the caller */
static PyObject *
unicode_encode_call_errorhandler(const char *errors,
                                 PyObject **errorHandler,
                                 const char *encoding, const char *reason,
                                 PyObject *unicode, PyObject **exceptionObject,
                                 Py_ssize_t startpos, Py_ssize_t endpos,
                                 Py_ssize_t *newpos)
{
    static const char *argparse = "On;encoding error handler must return (str/bytes, int) tuple";
    Py_ssize_t len;
    PyObject *restuple;
    PyObject *resunicode;

    if (*errorHandler == NULL) {
        *errorHandler = PyCodec_LookupError(errors);
        if (*errorHandler == NULL)
            return NULL;
    }

    len = PyUnicode_GET_LENGTH(unicode);

    make_encode_exception(exceptionObject,
                          encoding, unicode, startpos, endpos, reason);
    if (*exceptionObject == NULL)
        return NULL;

    restuple = PyObject_CallOneArg(*errorHandler, *exceptionObject);
    if (restuple == NULL)
        return NULL;
    if (!PyTuple_Check(restuple)) {
        PyErr_SetString(PyExc_TypeError, &argparse[3]);
        Py_DECREF(restuple);
        return NULL;
    }
    if (!PyArg_ParseTuple(restuple, argparse,
                          &resunicode, newpos)) {
        Py_DECREF(restuple);
        return NULL;
    }
    if (!PyUnicode_Check(resunicode) && !PyBytes_Check(resunicode)) {
        PyErr_SetString(PyExc_TypeError, &argparse[3]);
        Py_DECREF(restuple);
        return NULL;
    }
    if (*newpos<0)
        *newpos = len + *newpos;
    if (*newpos<0 || *newpos>len) {
        PyErr_Format(PyExc_IndexError, "position %zd from error handler out of bounds", *newpos);
        Py_DECREF(restuple);
        return NULL;
    }
    Py_INCREF(resunicode);
    Py_DECREF(restuple);
    return resunicode;
}

static PyObject *
unicode_encode_ucs1(PyObject *unicode,
                    const char *errors,
                    const Py_UCS4 limit)
{
    /* input state */
    Py_ssize_t pos=0, size;
    unicode_scan reader;
    const char *encoding = (limit == 256) ? "latin-1" : "ascii";
    const char *reason = (limit == 256) ? "ordinal not in range(256)" : "ordinal not in range(128)";
    PyObject *error_handler_obj = NULL;
    PyObject *exc = NULL;
    _Py_error_handler error_handler = _Py_ERROR_UNKNOWN;
    PyObject *rep = NULL;

    size = PyUnicode_GET_LENGTH(unicode);
    unicode_scan_init(&reader, unicode);
    /* allocate enough for a simple encoding without
       replacements, if we need more, we'll resize */
    if (size == 0)
        return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);

    /* output object */
    PyBytesWriter *writer = PyBytesWriter_Create(size);
    if (writer == NULL) {
        return NULL;
    }
    /* pointer into the output */
    char *str = PyBytesWriter_GetData(writer);

    while (pos < size) {
        unicode_scan next = reader;
        Py_UCS4 ch = unicode_scan_next(&next, pos);

        /* can we encode this? */
        if (ch < limit) {
            /* no overflow check, because we know that the space is enough */
            *str++ = (char)ch;
            ++pos;
            reader = next;
        }
        else {
            Py_ssize_t newpos, i;
            /* startpos for collecting unencodable chars */
            Py_ssize_t collstart = pos;
            Py_ssize_t collend = collstart + 1;
            /* find all unecodable characters */

            while (collend < size) {
                unicode_scan peek = next;
                if (unicode_scan_next(&peek, collend) < limit) {
                    break;
                }
                next = peek;
                ++collend;
            }

            /* Only overallocate the buffer if it's not the last write */
            writer->overallocate = (collend < size);

            /* cache callback name lookup (if not done yet, i.e. it's the first error) */
            if (error_handler == _Py_ERROR_UNKNOWN)
                error_handler = _Py_GetErrorHandler(errors);

            switch (error_handler) {
            case _Py_ERROR_STRICT:
                raise_encode_exception(&exc, encoding, unicode, collstart, collend, reason);
                goto onError;

            case _Py_ERROR_REPLACE:
                memset(str, '?', collend - collstart);
                str += (collend - collstart);
                _Py_FALLTHROUGH;
            case _Py_ERROR_IGNORE:
                pos = collend;
                break;

            case _Py_ERROR_BACKSLASHREPLACE:
                str = backslashreplace(writer, str,
                                       reader, collstart, collend);
                if (str == NULL)
                    goto onError;
                pos = collend;
                break;

            case _Py_ERROR_XMLCHARREFREPLACE:
                str = xmlcharrefreplace(writer, str,
                                        reader, collstart, collend);
                if (str == NULL)
                    goto onError;
                pos = collend;
                break;

            case _Py_ERROR_SURROGATEESCAPE: {
                unicode_scan escape = reader;
                for (i = collstart; i < collend; ++i) {
                    ch = unicode_scan_next(&escape, i);
                    if (ch < 0xdc80 || 0xdcff < ch) {
                        /* Not a UTF-8b surrogate */
                        break;
                    }
                    *str++ = (char)(ch - 0xdc00);
                    ++pos;
                }
                if (i >= collend)
                    break;
                collstart = pos;
                assert(collstart != collend);
                _Py_FALLTHROUGH;
            }

            default:
                rep = unicode_encode_call_errorhandler(errors, &error_handler_obj,
                                                       encoding, reason, unicode, &exc,
                                                       collstart, collend, &newpos);
                if (rep == NULL)
                    goto onError;

                if (newpos < collstart) {
                    writer->overallocate = 1;
                    str = PyBytesWriter_GrowAndUpdatePointer(writer,
                                                             collstart - newpos,
                                                             str);
                    if (str == NULL) {
                        goto onError;
                    }
                }
                else {
                    /* Only overallocate the buffer if it's not the last write */
                    writer->overallocate = (newpos < size);

                    /* subtract preallocated bytes */
                    if (PyBytesWriter_Grow(writer, -(newpos - collstart)) < 0) {
                        goto onError;
                    }
                }

                Py_ssize_t rep_len = PyBytes_Check(rep)
                    ? PyBytes_GET_SIZE(rep) : PyUnicode_GET_LENGTH(rep);
                str = PyBytesWriter_GrowAndUpdatePointer(writer, rep_len, str);
                if (str == NULL) {
                    goto onError;
                }
                if (PyBytes_Check(rep)) {
                    memcpy(str, PyBytes_AS_STRING(rep), rep_len);
                    str += rep_len;
                }
                else {
                    Py_ssize_t cursor = 0;
                    Py_UCS4 value;
                    while (_PyUnicode_Next(rep, &cursor, &value)) {
                        if (value >= limit) {
                            raise_encode_exception(&exc, encoding, unicode,
                                                   collstart, collend, reason);
                            goto onError;
                        }
                        *str++ = (char)value;
                    }
                }

                pos = newpos;
                Py_CLEAR(rep);
            }

            if (pos == collend) {
                reader = next;
            }
            else {
                /* Only callbacks can jump outside the failing run. */
                unicode_scan_seek(&reader, unicode, pos);
            }

            /* If overallocation was disabled, ensure that it was the last
               write. Otherwise, we missed an optimization */
            assert(writer->overallocate || pos == size);
        }
    }

    Py_XDECREF(error_handler_obj);
    Py_XDECREF(exc);
    return PyBytesWriter_FinishWithPointer(writer, str);

  onError:
    Py_XDECREF(rep);
    PyBytesWriter_Discard(writer);
    Py_XDECREF(error_handler_obj);
    Py_XDECREF(exc);
    return NULL;
}

PyObject *
_PyUnicode_AsLatin1String(PyObject *unicode, const char *errors)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }
    /* Fast path: if it is a one-byte string, construct
       bytes object directly. */
    if (PyUnicode_KIND(unicode) == PyUnicode_1BYTE_KIND) {
        if (_PyASCIIObject_CAST(unicode)->state.utf8_storage) {
            return unicode_utf8_as_latin1(unicode);
        }
        return PyBytes_FromStringAndSize(PyUnicode_DATA(unicode),
                                         PyUnicode_GET_LENGTH(unicode));
    }
    /* Non-Latin-1 characters present. Defer to above function to
       raise the exception. */
    return unicode_encode_ucs1(unicode, errors, 256);
}

PyObject*
PyUnicode_AsLatin1String(PyObject *unicode)
{
    return _PyUnicode_AsLatin1String(unicode, NULL);
}

/* --- 7-bit ASCII Codec -------------------------------------------------- */

PyObject *
PyUnicode_DecodeASCII(const char *s,
                      Py_ssize_t size,
                      const char *errors)
{
    const char *starts = s;
    const char *e = s + size;
    PyObject *error_handler_obj = NULL;
    PyObject *exc = NULL;
    _Py_error_handler error_handler = _Py_ERROR_UNKNOWN;

    if (size == 0)
        _Py_RETURN_UNICODE_EMPTY();

    /* ASCII is equivalent to the first 128 ordinals in Unicode. */
    if (size == 1 && (unsigned char)s[0] < 128) {
        return get_latin1_char((unsigned char)s[0]);
    }

    // Shortcut for simple case
    PyObject *u = PyUnicode_New(size, 127);
    if (u == NULL) {
        return NULL;
    }
    Py_ssize_t outpos = ascii_decode(s, e, PyUnicode_1BYTE_DATA(u));
    if (outpos == size) {
        return u;
    }

    _PyUnicodeWriter writer;
    _PyUnicodeWriter_Init(&writer);
    writer.min_length = size;
    writer.overallocate = 1;
    int append_result = _PyUnicodeWriter_WriteASCIIString(&writer,
        PyUnicode_DATA(u), outpos);
    Py_DECREF(u);
    if (append_result < 0)
        goto onError;
    s += outpos;
    Py_ssize_t startinpos, endinpos;

    while (s < e) {
        unsigned char c = (unsigned char)*s;
        if (c < 128) {
            if (_PyUnicodeWriter_WriteCharInline(&writer, c) < 0)
                goto onError;
            ++s;
            continue;
        }

        /* byte outsize range 0x00..0x7f: call the error handler */

        if (error_handler == _Py_ERROR_UNKNOWN)
            error_handler = _Py_GetErrorHandler(errors);

        switch (error_handler)
        {
        case _Py_ERROR_REPLACE:
        case _Py_ERROR_SURROGATEESCAPE:
            if (_PyUnicodeWriter_WriteCharInline(&writer,
                    error_handler == _Py_ERROR_REPLACE ? 0xfffd : c + 0xdc00) < 0)
                goto onError;
            ++s;
            break;

        case _Py_ERROR_IGNORE:
            ++s;
            break;

        default:
            startinpos = s-starts;
            endinpos = startinpos + 1;
            if (unicode_decode_call_errorhandler_writer(
                    errors, &error_handler_obj,
                    "ascii", "ordinal not in range(128)",
                    &starts, &e, &startinpos, &endinpos, &exc, &s,
                    &writer))
                goto onError;
        }
    }
    Py_XDECREF(error_handler_obj);
    Py_XDECREF(exc);
    return _PyUnicodeWriter_Finish(&writer);

  onError:
    _PyUnicodeWriter_Dealloc(&writer);
    Py_XDECREF(error_handler_obj);
    Py_XDECREF(exc);
    return NULL;
}

PyObject *
_PyUnicode_AsASCIIString(PyObject *unicode, const char *errors)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }
    /* Fast path: if it is an ASCII-only string, construct bytes object
       directly. Else defer to above function to raise the exception. */
    if (PyUnicode_IS_ASCII(unicode))
        return PyBytes_FromStringAndSize(PyUnicode_DATA(unicode),
                                         PyUnicode_GET_LENGTH(unicode));
    return unicode_encode_ucs1(unicode, errors, 128);
}

PyObject *
PyUnicode_AsASCIIString(PyObject *unicode)
{
    return _PyUnicode_AsASCIIString(unicode, NULL);
}

#ifdef MS_WINDOWS

/* --- MBCS codecs for Windows -------------------------------------------- */

#if SIZEOF_INT < SIZEOF_SIZE_T
#define NEED_RETRY
#endif

/* INT_MAX is the theoretical largest chunk (or INT_MAX / 2 when
   transcoding from UTF-16), but INT_MAX / 4 performs better in
   both cases also and avoids partial characters overrunning the
   length limit in MultiByteToWideChar on Windows */
#define DECODING_CHUNK_SIZE (INT_MAX/4)

#ifndef WC_ERR_INVALID_CHARS
#  define WC_ERR_INVALID_CHARS 0x0080
#endif

static const char*
code_page_name(UINT code_page, PyObject **obj)
{
    *obj = NULL;
    if (code_page == CP_ACP)
        return "mbcs";

    *obj = PyBytes_FromFormat("cp%u", code_page);
    if (*obj == NULL)
        return NULL;
    return PyBytes_AS_STRING(*obj);
}

static DWORD
decode_code_page_flags(UINT code_page)
{
    if (code_page == CP_UTF7) {
        /* The CP_UTF7 decoder only supports flags=0 */
        return 0;
    }
    else
        return MB_ERR_INVALID_CHARS;
}

/*
 * Decode a byte string from a Windows code page into unicode object in strict
 * mode.
 *
 * Returns consumed size if succeed, returns -2 on decode error, or raise an
 * OSError and returns -1 on other error.
 */
static int
decode_code_page_strict(UINT code_page,
                        wchar_t **buf,
                        Py_ssize_t *bufsize,
                        const char *in,
                        int insize)
{
    DWORD flags = MB_ERR_INVALID_CHARS;
    wchar_t *out;
    DWORD outsize;

    /* First get the size of the result */
    assert(insize > 0);
    while ((outsize = MultiByteToWideChar(code_page, flags,
                                          in, insize, NULL, 0)) <= 0)
    {
        if (!flags || GetLastError() != ERROR_INVALID_FLAGS) {
            goto error;
        }
        /* For some code pages (e.g. UTF-7) flags must be set to 0. */
        flags = 0;
    }

    /* Extend a wchar_t* buffer */
    Py_ssize_t n = *bufsize;   /* Get the current length */
    if (widechar_resize(buf, bufsize, n + outsize) < 0) {
        return -1;
    }
    out = *buf + n;

    /* Do the conversion */
    outsize = MultiByteToWideChar(code_page, flags, in, insize, out, outsize);
    if (outsize <= 0)
        goto error;
    return insize;

error:
    if (GetLastError() == ERROR_NO_UNICODE_TRANSLATION)
        return -2;
    PyErr_SetFromWindowsErr(0);
    return -1;
}

/*
 * Decode a byte string from a code page into unicode object with an error
 * handler.
 *
 * Returns consumed size if succeed, or raise an OSError or
 * UnicodeDecodeError exception and returns -1 on error.
 */
static int
decode_code_page_errors(UINT code_page,
                        wchar_t **buf,
                        Py_ssize_t *bufsize,
                        const char *in, const int size,
                        const char *errors, int final)
{
    const char *startin = in;
    const char *endin = in + size;
    DWORD flags = MB_ERR_INVALID_CHARS;
    /* Ideally, we should get reason from FormatMessage. This is the Windows
       2000 English version of the message. */
    const char *reason = "No mapping for the Unicode character exists "
                         "in the target code page.";
    /* each step cannot decode more than 1 character, but a character can be
       represented as a surrogate pair */
    wchar_t buffer[2], *out;
    int insize;
    Py_ssize_t outsize;
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;
    PyObject *encoding_obj = NULL;
    const char *encoding;
    DWORD err;
    int ret = -1;

    assert(size > 0);

    encoding = code_page_name(code_page, &encoding_obj);
    if (encoding == NULL)
        return -1;

    if ((errors == NULL || strcmp(errors, "strict") == 0) && final) {
        /* The last error was ERROR_NO_UNICODE_TRANSLATION, then we raise a
           UnicodeDecodeError. */
        make_decode_exception(&exc, encoding, in, size, 0, 0, reason);
        if (exc != NULL) {
            PyCodec_StrictErrors(exc);
            Py_CLEAR(exc);
        }
        goto error;
    }

    /* Extend a wchar_t* buffer */
    Py_ssize_t n = *bufsize;   /* Get the current length */
    if (size > (PY_SSIZE_T_MAX - n) / (Py_ssize_t)Py_ARRAY_LENGTH(buffer)) {
        PyErr_NoMemory();
        goto error;
    }
    if (widechar_resize(buf, bufsize, n + size * Py_ARRAY_LENGTH(buffer)) < 0) {
        goto error;
    }
    out = *buf + n;

    /* Decode the byte string character per character */
    while (in < endin)
    {
        /* Decode a character */
        insize = 1;
        do
        {
            outsize = MultiByteToWideChar(code_page, flags,
                                          in, insize,
                                          buffer, Py_ARRAY_LENGTH(buffer));
            if (outsize > 0)
                break;
            err = GetLastError();
            if (err == ERROR_INVALID_FLAGS && flags) {
                /* For some code pages (e.g. UTF-7) flags must be set to 0. */
                flags = 0;
                continue;
            }
            if (err != ERROR_NO_UNICODE_TRANSLATION
                && err != ERROR_INSUFFICIENT_BUFFER)
            {
                PyErr_SetFromWindowsErr(err);
                goto error;
            }
            insize++;
        }
        /* 4=maximum length of a UTF-8 sequence */
        while (insize <= 4 && (in + insize) <= endin);

        if (outsize <= 0) {
            Py_ssize_t startinpos, endinpos, outpos;

            /* last character in partial decode? */
            if (in + insize >= endin && !final)
                break;

            startinpos = in - startin;
            endinpos = startinpos + 1;
            outpos = out - *buf;
            if (unicode_decode_call_errorhandler_wchar(
                    errors, &errorHandler,
                    encoding, reason,
                    &startin, &endin, &startinpos, &endinpos, &exc, &in,
                    buf, bufsize, &outpos))
            {
                goto error;
            }
            out = *buf + outpos;
        }
        else {
            in += insize;
            memcpy(out, buffer, outsize * sizeof(wchar_t));
            out += outsize;
        }
    }

    /* Shrink the buffer */
    assert(out - *buf <= *bufsize);
    *bufsize = out - *buf;
    /* (in - startin) <= size and size is an int */
    ret = Py_SAFE_DOWNCAST(in - startin, Py_ssize_t, int);

error:
    Py_XDECREF(encoding_obj);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return ret;
}

static PyObject *
decode_code_page_stateful(int code_page,
                          const char *s, Py_ssize_t size,
                          const char *errors, Py_ssize_t *consumed)
{
    wchar_t *buf = NULL;
    Py_ssize_t bufsize = 0;
    int chunk_size, final, converted, done;

    if (code_page < 0) {
        PyErr_SetString(PyExc_ValueError, "invalid code page number");
        return NULL;
    }
    if (size < 0) {
        PyErr_BadInternalCall();
        return NULL;
    }

    if (consumed)
        *consumed = 0;

    do
    {
#ifdef NEED_RETRY
        if (size > DECODING_CHUNK_SIZE) {
            chunk_size = DECODING_CHUNK_SIZE;
            final = 0;
            done = 0;
        }
        else
#endif
        {
            chunk_size = (int)size;
            final = (consumed == NULL);
            done = 1;
        }

        if (chunk_size == 0 && done) {
            if (buf != NULL)
                break;
            _Py_RETURN_UNICODE_EMPTY();
        }

        converted = decode_code_page_strict(code_page, &buf, &bufsize,
                                            s, chunk_size);
        if (converted == -2)
            converted = decode_code_page_errors(code_page, &buf, &bufsize,
                                                s, chunk_size,
                                                errors, final);
        assert(converted != 0 || done);

        if (converted < 0) {
            PyMem_Free(buf);
            return NULL;
        }

        if (consumed)
            *consumed += converted;

        s += converted;
        size -= converted;
    } while (!done);

    PyObject *v = PyUnicode_FromWideChar(buf, bufsize);
    PyMem_Free(buf);
    return v;
}

PyObject *
PyUnicode_DecodeCodePageStateful(int code_page,
                                 const char *s,
                                 Py_ssize_t size,
                                 const char *errors,
                                 Py_ssize_t *consumed)
{
    return decode_code_page_stateful(code_page, s, size, errors, consumed);
}

PyObject *
PyUnicode_DecodeMBCSStateful(const char *s,
                             Py_ssize_t size,
                             const char *errors,
                             Py_ssize_t *consumed)
{
    return decode_code_page_stateful(CP_ACP, s, size, errors, consumed);
}

PyObject *
PyUnicode_DecodeMBCS(const char *s,
                     Py_ssize_t size,
                     const char *errors)
{
    return PyUnicode_DecodeMBCSStateful(s, size, errors, NULL);
}

/* WideCharToMultiByte() only supports some code pages with flags=0 and
   lpUsedDefaultChar=NULL, see its documentation.  Unencodable characters
   are silently replaced then, so they are detected by decoding the result
   back (see encode_code_page_lossy()). */
static int
encode_code_page_zero_flags(UINT code_page)
{
    switch (code_page) {
    case 42:                            /* Symbol */
    case 50220: case 50221: case 50222: /* ISO-2022-JP */
    case 50225:                         /* ISO-2022-KR */
    case 50227: case 50229:             /* ISO-2022-CN */
    case 52936:                         /* HZ-GB2312 */
    case 54936:                         /* GB18030 */
    case CP_UTF7:
        return 1;
    default:
        return 57002 <= code_page && code_page <= 57011;  /* ISCII */
    }
}

static DWORD
encode_code_page_flags(UINT code_page, const char *errors)
{
    if (code_page == CP_UTF8) {
        return WC_ERR_INVALID_CHARS;
    }
    else if (encode_code_page_zero_flags(code_page)) {
        return 0;
    }
    else {
        if (errors != NULL && strcmp(errors, "replace") == 0)
            return 0;
        else
            return WC_NO_BEST_FIT_CHARS;
    }
}

/* Code pages encoded without WC_NO_BEST_FIT_CHARS and lpUsedDefaultChar
   need the result to be decoded back to detect replaced characters.
   UTF-7 encodes every character, so it is exempted. */
static int
encode_code_page_check_lossy(UINT code_page)
{
    return code_page != CP_UTF7 && encode_code_page_zero_flags(code_page);
}

/*
 * Check whether some characters were replaced when encoding, i.e. whether
 * the encoded string is not decoded back into the original string.
 *
 * Returns 1 if some characters were replaced, 0 if not, or raise an OSError
 * and returns -1 on error.
 */
static int
encode_code_page_lossy(UINT code_page,
                       const wchar_t *p, int size,
                       const char *out, int outsize)
{
    wchar_t *decoded;
    int n, lossy;

    /* A result which does not fit in size characters differs from
       the original string. */
    decoded = PyMem_New(wchar_t, size);
    if (decoded == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    n = MultiByteToWideChar(code_page, 0, out, outsize, decoded, size);
    if (n > 0) {
        lossy = (n != size ||
                 memcmp(decoded, p, (size_t)size * sizeof(wchar_t)) != 0);
    }
    else if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        lossy = 1;
    }
    else {
        PyErr_SetFromWindowsErr(0);
        lossy = -1;
    }
    PyMem_Free(decoded);
    return lossy;
}

/*
 * Encode a Unicode string to a Windows code page into a byte string in strict
 * mode.
 *
 * Returns consumed characters if succeed, returns -2 on encode error, or raise
 * an OSError and returns -1 on other error.
 */
static int
encode_code_page_strict(UINT code_page, PyBytesWriter **writer,
                        PyObject *unicode, Py_ssize_t offset, int len,
                        const char* errors)
{
    BOOL usedDefaultChar = FALSE;
    BOOL *pusedDefaultChar = &usedDefaultChar;
    int outsize;
    wchar_t *p;
    Py_ssize_t size;
    const DWORD flags = encode_code_page_flags(code_page, NULL);
    char *out;
    Py_ssize_t start;
    /* Create a substring so that we can get the UTF-16 representation
       of just the slice under consideration. */
    PyObject *substring;
    int ret = -1;

    assert(len > 0);

    if (code_page != CP_UTF8 && !encode_code_page_zero_flags(code_page))
        pusedDefaultChar = &usedDefaultChar;
    else
        pusedDefaultChar = NULL;

    substring = PyUnicode_Substring(unicode, offset, offset+len);
    if (substring == NULL)
        return -1;
    p = PyUnicode_AsWideCharString(substring, &size);
    Py_CLEAR(substring);
    if (p == NULL) {
        return -1;
    }
    assert(size <= INT_MAX);

    /* First get the size of the result */
    outsize = WideCharToMultiByte(code_page, flags,
                                  p, (int)size,
                                  NULL, 0,
                                  NULL, pusedDefaultChar);
    if (outsize <= 0)
        goto error;
    /* If we used a default char, then we failed! */
    if (pusedDefaultChar && *pusedDefaultChar) {
        ret = -2;
        goto done;
    }

    if (*writer == NULL) {
        /* Create string object */
        start = 0;
        *writer = PyBytesWriter_Create(outsize);
        if (*writer == NULL) {
            goto done;
        }
        out = PyBytesWriter_GetData(*writer);
    }
    else {
        /* Extend string object */
        start = PyBytesWriter_GetSize(*writer);
        if (PyBytesWriter_Grow(*writer, outsize) < 0) {
            goto done;
        }
        out = (char*)PyBytesWriter_GetData(*writer) + start;
    }

    /* Do the conversion */
    outsize = WideCharToMultiByte(code_page, flags,
                                  p, (int)size,
                                  out, outsize,
                                  NULL, pusedDefaultChar);
    if (outsize <= 0)
        goto error;
    if (pusedDefaultChar && *pusedDefaultChar) {
        ret = -2;
        goto done;
    }
    if (encode_code_page_check_lossy(code_page)) {
        int lossy = encode_code_page_lossy(code_page, p, (int)size,
                                           out, outsize);
        if (lossy < 0) {
            goto done;
        }
        if (lossy) {
            /* Drop the lossy result, it will be re-encoded with an error
               handler. */
            if (PyBytesWriter_Resize(*writer, start) < 0) {
                goto done;
            }
            ret = -2;
            goto done;
        }
    }
    ret = 0;

done:
    PyMem_Free(p);
    return ret;

error:
    if (GetLastError() == ERROR_NO_UNICODE_TRANSLATION) {
        ret = -2;
        goto done;
    }
    PyErr_SetFromWindowsErr(0);
    goto done;
}

/*
 * Encode a Unicode string to a Windows code page into a byte string using an
 * error handler.
 *
 * Returns consumed characters if succeed, or raise an OSError and returns
 * -1 on other error.
 */
static int
encode_code_page_errors(UINT code_page, PyBytesWriter **writer,
                        PyObject *unicode, Py_ssize_t unicode_offset,
                        Py_ssize_t insize, const char* errors)
{
    const DWORD flags = encode_code_page_flags(code_page, errors);
    Py_ssize_t pos = unicode_offset;
    Py_ssize_t endin = unicode_offset + insize;
    /* Ideally, we should get reason from FormatMessage. This is the Windows
       2000 English version of the message. */
    const char *reason = "invalid character";
    /* 4=maximum length of a UTF-8 sequence, 16 is enough for a character
       encoded together with escape sequences (e.g. in ISO-2022) */
    char buffer[16];
    int maxcharsize;
    BOOL usedDefaultChar = FALSE, *pusedDefaultChar;
    Py_ssize_t outsize;
    char *out;
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;
    PyObject *encoding_obj = NULL;
    const char *encoding;
    Py_ssize_t newpos;
    PyObject *rep;
    int ret = -1;

    assert(insize > 0);

    encoding = code_page_name(code_page, &encoding_obj);
    if (encoding == NULL)
        return -1;

    if (errors == NULL || strcmp(errors, "strict") == 0) {
        /* The last error was ERROR_NO_UNICODE_TRANSLATION,
           then we raise a UnicodeEncodeError. */
        make_encode_exception(&exc, encoding, unicode, 0, 0, reason);
        if (exc != NULL) {
            PyCodec_StrictErrors(exc);
            Py_DECREF(exc);
        }
        Py_XDECREF(encoding_obj);
        return -1;
    }

    if (code_page != CP_UTF8 && !encode_code_page_zero_flags(code_page))
        pusedDefaultChar = &usedDefaultChar;
    else
        pusedDefaultChar = NULL;

    /* Only code pages encoded with flags=0 can need more than 4 bytes
       per character. */
    maxcharsize = encode_code_page_zero_flags(code_page)
                  ? (int)Py_ARRAY_LENGTH(buffer) : 4;

    if (maxcharsize > PY_SSIZE_T_MAX / insize) {
        PyErr_NoMemory();
        goto error;
    }
    outsize = insize * maxcharsize;

    if (*writer == NULL) {
        /* Create string object */
        *writer = PyBytesWriter_Create(outsize);
        if (*writer == NULL) {
            goto error;
        }
        out = PyBytesWriter_GetData(*writer);
    }
    else {
        /* Extend string object */
        Py_ssize_t n = PyBytesWriter_GetSize(*writer);
        if (PyBytesWriter_Grow(*writer, outsize) < 0) {
            goto error;
        }
        out = (char*)PyBytesWriter_GetData(*writer) + n;
    }

    unicode_scan reader;
    unicode_scan_init(&reader, unicode);
    if (pos) {
        unicode_scan_seek(&reader, unicode, pos);
    }
    /* Encode the string character per character */
    while (pos < endin)
    {
        Py_UCS4 ch = unicode_scan_next(&reader, pos);
        wchar_t chars[2];
        int charsize;
        if (ch < 0x10000) {
            chars[0] = (wchar_t)ch;
            charsize = 1;
        }
        else {
            chars[0] = Py_UNICODE_HIGH_SURROGATE(ch);
            chars[1] = Py_UNICODE_LOW_SURROGATE(ch);
            charsize = 2;
        }

        outsize = WideCharToMultiByte(code_page, flags,
                                      chars, charsize,
                                      buffer, maxcharsize,
                                      NULL, pusedDefaultChar);
        if (outsize > 0) {
            int lossy = (pusedDefaultChar != NULL && *pusedDefaultChar);
            if (!lossy && encode_code_page_check_lossy(code_page)) {
                lossy = encode_code_page_lossy(code_page, chars, charsize,
                                               buffer, (int)outsize);
                if (lossy < 0) {
                    goto error;
                }
            }
            if (!lossy)
            {
                pos++;
                memcpy(out, buffer, outsize);
                out += outsize;
                continue;
            }
        }
        else if (GetLastError() != ERROR_NO_UNICODE_TRANSLATION) {
            PyErr_SetFromWindowsErr(0);
            goto error;
        }

        rep = unicode_encode_call_errorhandler(
                  errors, &errorHandler, encoding, reason,
                  unicode, &exc,
                  pos, pos + 1, &newpos);
        if (rep == NULL)
            goto error;

        Py_ssize_t morebytes = pos - newpos;
        if (PyBytes_Check(rep)) {
            outsize = PyBytes_GET_SIZE(rep);
            morebytes += outsize;
            if (morebytes > 0) {
                out = PyBytesWriter_GrowAndUpdatePointer(*writer, morebytes, out);
                if (out == NULL) {
                    Py_DECREF(rep);
                    goto error;
                }
            }
            memcpy(out, PyBytes_AS_STRING(rep), outsize);
            out += outsize;
        }
        else {
            outsize = PyUnicode_GET_LENGTH(rep);
            morebytes += outsize;
            if (morebytes > 0) {
                out = PyBytesWriter_GrowAndUpdatePointer(*writer, morebytes, out);
                if (out == NULL) {
                    Py_DECREF(rep);
                    goto error;
                }
            }
            Py_ssize_t cursor = 0;
            Py_UCS4 ch;
            while (_PyUnicode_Next(rep, &cursor, &ch)) {
                if (ch > 127) {
                    raise_encode_exception(&exc,
                        encoding, unicode,
                        pos, pos + 1,
                        "unable to encode error handler result to ASCII");
                    Py_DECREF(rep);
                    goto error;
                }
                *out = (unsigned char)ch;
                out++;
            }
        }
        if (newpos != pos + 1) {
            unicode_scan_seek(&reader, unicode, newpos);
        }
        pos = newpos;
        Py_DECREF(rep);
    }
    /* write a NUL byte */
    *out = 0;
    outsize = out - (char*)PyBytesWriter_GetData(*writer);
    assert(outsize <= PyBytesWriter_GetSize(*writer));
    if (PyBytesWriter_Resize(*writer, outsize) < 0) {
        goto error;
    }
    ret = 0;

error:
    Py_XDECREF(encoding_obj);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return ret;
}


PyObject *
PyUnicode_EncodeCodePage(int code_page,
                         PyObject *unicode,
                         const char *errors)
{
    Py_ssize_t len;
    PyBytesWriter *writer = NULL;
    Py_ssize_t offset;
    int chunk_len, ret, done;

    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }

    len = PyUnicode_GET_LENGTH(unicode);

    if (code_page < 0) {
        PyErr_SetString(PyExc_ValueError, "invalid code page number");
        return NULL;
    }

    if (len == 0)
        return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);

    offset = 0;
    do
    {
#ifdef NEED_RETRY
        if (len > DECODING_CHUNK_SIZE) {
            chunk_len = DECODING_CHUNK_SIZE;
            done = 0;
        }
        else
#endif
        {
            chunk_len = (int)len;
            done = 1;
        }

        ret = encode_code_page_strict(code_page, &writer,
                                      unicode, offset, chunk_len,
                                      errors);
        if (ret == -2)
            ret = encode_code_page_errors(code_page, &writer,
                                          unicode, offset,
                                          chunk_len, errors);
        if (ret < 0) {
            PyBytesWriter_Discard(writer);
            return NULL;
        }

        offset += chunk_len;
        len -= chunk_len;
    } while (!done);

    return PyBytesWriter_Finish(writer);
}


PyObject *
PyUnicode_AsMBCSString(PyObject *unicode)
{
    return PyUnicode_EncodeCodePage(CP_ACP, unicode, NULL);
}

#undef NEED_RETRY

#endif /* MS_WINDOWS */

/* --- iconv Codec -------------------------------------------------------- */

#ifdef _Py_HAVE_ICONV

/* iconv pivot: native-endian UTF-32, a raw array of Py_UCS4.  One input unit is
   one code point, so error handlers get the exact position.  A platform whose
   iconv lacks a UTF-32 endpoint (e.g. UTF-8-only OpenBSD) reports every encoding
   as unavailable. */
#if PY_BIG_ENDIAN
#  define ICONV_PIVOT "UTF-32BE"
#else
#  define ICONV_PIVOT "UTF-32LE"
#endif

static iconv_t
iconv_open_or_set_error(const char *tocode, const char *fromcode,
                        const char *encoding)
{
    iconv_t cd = iconv_open(tocode, fromcode);
    if (cd == (iconv_t)-1) {
        if (errno == EINVAL) {
            PyErr_Format(PyExc_LookupError, "unknown encoding: %s", encoding);
        }
        else {
            PyErr_SetFromErrno(PyExc_OSError);
        }
    }
    return cd;
}

/*
 * Decode bytes with iconv() into a str.
 *
 * The input is converted to native-endian UTF-32 one chunk at a time and
 * appended to a _PyUnicodeWriter.  If *consumed* is non-NULL the decode is
 * stateful: a trailing incomplete sequence stops and sets *consumed*.
 */
PyObject *
_PyUnicode_DecodeIconv(const char *encoding,
                       const char *s, Py_ssize_t size,
                       const char *errors, Py_ssize_t *consumed)
{
    if (size < 0) {
        PyErr_BadInternalCall();
        return NULL;
    }

    iconv_t cd = iconv_open_or_set_error(ICONV_PIVOT, encoding, encoding);
    if (cd == (iconv_t)-1) {
        return NULL;
    }

    /* Scratch buffer for one iconv() output chunk, as UTF-32 code points. */
    Py_UCS4 chunk[1024];
    const char *starts = s;
    const char *in = s;
    const char *inend = s + size;
    _PyUnicodeWriter writer;
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;

    _PyUnicodeWriter_Init(&writer);
    writer.min_length = size;

    while (in < inend) {
        char *inptr = (char *)in;
        size_t inleft = (size_t)(inend - in);
        char *outptr = (char *)chunk;
        size_t outleft = sizeof(chunk);

        /* Cast the input buffer through void*: iconv() declares its second
           argument as "char **" on most systems but "const char **" on some
           (e.g. illumos), and void* converts to either without a warning. */
        size_t ret = iconv(cd, (void *)&inptr, &inleft, &outptr, &outleft);
        int err = errno;
        in = inptr;

        /* Append whatever code points this call produced. */
        Py_ssize_t nch = (Py_UCS4 *)outptr - chunk;
        if (nch > 0 && PyUnicodeWriter_WriteUCS4((PyUnicodeWriter *)&writer,
                                                 chunk, nch) < 0) {
            goto error;
        }

        if (ret != (size_t)-1) {
            assert(in == inend);
            break;
        }

        if (err == E2BIG) {
            /* The scratch buffer filled up; drain it and continue. */
            continue;
        }

        const char *reason;
        if (err == EINVAL) {
            /* Incomplete multibyte sequence at the end of the input. */
            if (consumed != NULL) {
                /* Stateful decoding: stop and report the consumed bytes. */
                break;
            }
            reason = "incomplete multibyte sequence";
        }
        else if (err == EILSEQ) {
            reason = "invalid multibyte sequence";
        }
        else {
            errno = err;
            PyErr_SetFromErrno(PyExc_OSError);
            goto error;
        }

        Py_ssize_t startinpos = in - starts;
        Py_ssize_t endinpos = startinpos + 1;
        if (unicode_decode_call_errorhandler_writer(
                errors, &errorHandler, encoding, reason,
                &starts, &inend, &startinpos, &endinpos, &exc, &in,
                &writer)) {
            goto error;
        }
        /* The error handler may have skipped bytes; reset the conversion
           descriptor to the initial shift state before continuing. */
        iconv(cd, NULL, NULL, NULL, NULL);
    }

    if (consumed != NULL) {
        *consumed = in - starts;
    }
    iconv_close(cd);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return _PyUnicodeWriter_Finish(&writer);

error:
    iconv_close(cd);
    _PyUnicodeWriter_Dealloc(&writer);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return NULL;
}

/* Grow the output buffer of a PyBytesWriter, keeping the raw cursor *pout and
   the end pointer *poutend valid.  Returns 0 on success, -1 on error. */
static int
iconv_grow_writer(PyBytesWriter *writer, char **pout, char **poutend)
{
    char *base = PyBytesWriter_GetData(writer);
    Py_ssize_t used = *pout - base;
    Py_ssize_t cursize = PyBytesWriter_GetSize(writer);
    Py_ssize_t growby = cursize > 0 ? cursize : 16;
    if (PyBytesWriter_Grow(writer, growby) < 0) {
        return -1;
    }
    base = PyBytesWriter_GetData(writer);
    *pout = base + used;
    *poutend = base + PyBytesWriter_GetSize(writer);
    return 0;
}

/*
 * Encode a str to bytes with iconv().
 *
 * An ASCII string is fed to iconv() as it is, and any other string as a
 * UTF-32 copy.  One input unit is one code point, so the unit index is the
 * string position.
 */
PyObject *
_PyUnicode_EncodeIconv(const char *encoding, PyObject *unicode,
                       const char *errors)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadArgument();
        return NULL;
    }

    Py_ssize_t ulen = PyUnicode_GET_LENGTH(unicode);
    const char *source;         /* iconv source encoding */
    const char *data;           /* the units to encode */
    Py_ssize_t unit;            /* bytes per code point in *data */
    Py_UCS4 *widened = NULL;    /* owned UTF-32 copy of a non-ASCII string */
    if (PyUnicode_IS_ASCII(unicode)) {
        source = "ISO-8859-1";
        data = (const char *)PyUnicode_1BYTE_DATA(unicode);
        unit = 1;
    }
    else {
        widened = PyUnicode_AsUCS4Copy(unicode);
        if (widened == NULL) {
            return NULL;
        }
        source = ICONV_PIVOT;
        data = (const char *)widened;
        unit = 4;
    }

    iconv_t cd = iconv_open_or_set_error(encoding, source, encoding);
    if (cd == (iconv_t)-1) {
        PyMem_Free(widened);
        return NULL;
    }

    PyBytesWriter *writer = NULL;
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;
    PyObject *result = NULL;
    const char *ustart = data;
    const char *up = data;
    const char *uend = data + (size_t)ulen * unit;
    int flushing = 0;
    int careful = 0;            /* feed one code point per iconv() call */

    /* A generous initial estimate for the output size. */
    writer = PyBytesWriter_Create(ulen + (ulen >> 1) + 16);
    if (writer == NULL) {
        goto done;
    }
    char *out = PyBytesWriter_GetData(writer);
    char *outend = out + PyBytesWriter_GetSize(writer);

    for (;;) {
        char *inptr = (char *)up;
        size_t inleft = (size_t)(uend - up);
        /* One code point at a time, to pin a substitution to its position. */
        if (careful && inleft > (size_t)unit) {
            inleft = (size_t)unit;
        }
        char *out_before = out;
        size_t outleft = (size_t)(outend - out);
        /* When the whole string is converted, a final iconv() call with a
           NULL input flushes any pending shift sequence (e.g. ISO-2022). */
        /* See the note above on the void* cast of the iconv() input buffer. */
        size_t ret = iconv(cd, flushing ? NULL : (void *)&inptr, &inleft, &out, &outleft);
        if (!flushing) {
            up = inptr;
        }

        if (ret != (size_t)-1) {
            if (flushing) {
                break;
            }
            /* A positive result counts nonreversible conversions: iconv()
               substituted an unencodable character instead of failing with
               EILSEQ (musl and *BSD citrus do this).  Treat it as unencodable
               and re-run one code point at a time to locate it. */
            if (ret > 0) {
                if (!careful) {
                    careful = 1;
                    iconv(cd, NULL, NULL, NULL, NULL);
                    out = PyBytesWriter_GetData(writer);
                    outend = out + PyBytesWriter_GetSize(writer);
                    up = ustart;
                    continue;
                }
                /* This code point was substituted; drop it and report it. */
                out = out_before;
                up -= unit;
            }
            else if (careful && up < uend) {
                continue;
            }
            else {
                /* All input consumed; switch to flushing the shift state. */
                flushing = 1;
                continue;
            }
        }
        else if (errno == E2BIG) {
            if (iconv_grow_writer(writer, &out, &outend) < 0) {
                goto done;
            }
            continue;
        }
        else if (errno != EILSEQ && errno != EINVAL) {
            PyErr_SetFromErrno(PyExc_OSError);
            goto done;
        }

        /* An unencodable code point at *up; one input unit is one code point. */
        Py_ssize_t pos = (up - ustart) / unit;
        Py_ssize_t newpos;
        PyObject *rep = unicode_encode_call_errorhandler(
                errors, &errorHandler, encoding, "invalid character",
                unicode, &exc, pos, pos + 1, &newpos);
        if (rep == NULL) {
            goto done;
        }

        const char *repdata;
        Py_ssize_t replen;
        PyObject *repbytes = NULL;
        if (PyBytes_Check(rep)) {
            repdata = PyBytes_AS_STRING(rep);
            replen = PyBytes_GET_SIZE(rep);
        }
        else {
            /* A str replacement is encoded through the same codec, but
               strictly: handling its errors in turn could never terminate. */
            assert(PyUnicode_Check(rep));
            repbytes = _PyUnicode_EncodeIconv(encoding, rep, NULL);
            Py_DECREF(rep);
            if (repbytes == NULL) {
                if (PyErr_ExceptionMatches(PyExc_UnicodeEncodeError)) {
                    /* Report the input the caller knows about, not the
                       replacement. */
                    PyErr_Clear();
                    raise_encode_exception(&exc, encoding, unicode, pos, pos + 1,
                            "unable to encode error handler result");
                }
                goto done;
            }
            repdata = PyBytes_AS_STRING(repbytes);
            replen = PyBytes_GET_SIZE(repbytes);
        }

        while (outend - out < replen) {
            if (iconv_grow_writer(writer, &out, &outend) < 0) {
                if (repbytes != NULL) {
                    Py_DECREF(repbytes);
                }
                else {
                    Py_DECREF(rep);
                }
                goto done;
            }
        }
        memcpy(out, repdata, replen);
        out += replen;
        if (repbytes != NULL) {
            Py_DECREF(repbytes);
        }
        else {
            Py_DECREF(rep);
        }
        up = ustart + (size_t)newpos * unit;
        /* Reset the shift state after the injected replacement bytes. */
        iconv(cd, NULL, NULL, NULL, NULL);
    }

    result = PyBytesWriter_FinishWithPointer(writer, out);
    writer = NULL;

done:
    if (writer != NULL) {
        PyBytesWriter_Discard(writer);
    }
    iconv_close(cd);
    PyMem_Free(widened);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return result;
}

#endif /* _Py_HAVE_ICONV */

/* --- Character Mapping Codec -------------------------------------------- */

static int
charmap_decode_string(const char *s,
                      Py_ssize_t size,
                      PyObject *mapping,
                      const char *errors,
                      _PyUnicodeWriter *writer)
{
    const char *starts = s;
    const char *e;
    Py_ssize_t startinpos, endinpos;
    PyObject *errorHandler = NULL, *exc = NULL;
    Py_ssize_t maplen;
    int mapkind;
    const void *mapdata;
    Py_UCS4 x;
    unsigned char ch;

    maplen = PyUnicode_GET_LENGTH(mapping);
    mapdata = PyUnicode_DATA(mapping);
    mapkind = PyUnicode_KIND(mapping);

    e = s + size;

    while (s < e) {
        ch = *s;

        if (ch < maplen)
            x = PyUnicode_READ(mapkind, mapdata, ch);
        else
            x = 0xfffe; /* invalid value */
        if (x == 0xfffe)
        {
            /* undefined mapping */
            startinpos = s-starts;
            endinpos = startinpos+1;
            if (unicode_decode_call_errorhandler_writer(
                    errors, &errorHandler,
                    "charmap", "character maps to <undefined>",
                    &starts, &e, &startinpos, &endinpos, &exc, &s,
                    writer)) {
                goto onError;
            }
            continue;
        }

        if (_PyUnicodeWriter_WriteCharInline(writer, x) < 0)
            goto onError;
        ++s;
    }
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return 0;

onError:
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return -1;
}

static int
charmap_decode_mapping(const char *s,
                       Py_ssize_t size,
                       PyObject *mapping,
                       const char *errors,
                       _PyUnicodeWriter *writer)
{
    const char *starts = s;
    const char *e;
    Py_ssize_t startinpos, endinpos;
    PyObject *errorHandler = NULL, *exc = NULL;
    unsigned char ch;
    PyObject *key, *item = NULL;

    e = s + size;

    while (s < e) {
        ch = *s;

        /* Get mapping (char ordinal -> integer, Unicode char or None) */
        key = PyLong_FromLong((long)ch);
        if (key == NULL)
            goto onError;

        int rc = PyMapping_GetOptionalItem(mapping, key, &item);
        Py_DECREF(key);
        if (rc == 0) {
            /* No mapping found means: mapping is undefined. */
            goto Undefined;
        }
        if (item == NULL) {
            if (PyErr_ExceptionMatches(PyExc_LookupError)) {
                /* No mapping found means: mapping is undefined. */
                PyErr_Clear();
                goto Undefined;
            } else
                goto onError;
        }

        /* Apply mapping */
        if (item == Py_None)
            goto Undefined;
        if (PyLong_Check(item)) {
            long value = PyLong_AsLong(item);
            if (value == 0xFFFE)
                goto Undefined;
            if (value < 0 || value > MAX_UNICODE) {
                PyErr_Format(PyExc_TypeError,
                             "character mapping must be in range(0x%lx)",
                             (unsigned long)MAX_UNICODE + 1);
                goto onError;
            }

            if (_PyUnicodeWriter_WriteCharInline(writer, value) < 0)
                goto onError;
        }
        else if (PyUnicode_Check(item)) {
            if (PyUnicode_GET_LENGTH(item) == 1) {
                Py_UCS4 value = PyUnicode_READ_CHAR(item, 0);
                if (value == 0xFFFE)
                    goto Undefined;
                if (_PyUnicodeWriter_WriteCharInline(writer, value) < 0)
                    goto onError;
            }
            else {
                writer->overallocate = 1;
                if (_PyUnicodeWriter_WriteStr(writer, item) == -1)
                    goto onError;
            }
        }
        else {
            /* wrong return value */
            PyErr_SetString(PyExc_TypeError,
                            "character mapping must return integer, None or str");
            goto onError;
        }
        Py_CLEAR(item);
        ++s;
        continue;

Undefined:
        /* undefined mapping */
        Py_CLEAR(item);
        startinpos = s-starts;
        endinpos = startinpos+1;
        if (unicode_decode_call_errorhandler_writer(
                errors, &errorHandler,
                "charmap", "character maps to <undefined>",
                &starts, &e, &startinpos, &endinpos, &exc, &s,
                writer)) {
            goto onError;
        }
    }
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return 0;

onError:
    Py_XDECREF(item);
    Py_XDECREF(errorHandler);
    Py_XDECREF(exc);
    return -1;
}

PyObject *
PyUnicode_DecodeCharmap(const char *s,
                        Py_ssize_t size,
                        PyObject *mapping,
                        const char *errors)
{
    _PyUnicodeWriter writer;

    /* Default to Latin-1 */
    if (mapping == NULL)
        return PyUnicode_DecodeLatin1(s, size, errors);

    if (size == 0)
        _Py_RETURN_UNICODE_EMPTY();
    _PyUnicodeWriter_Init(&writer);
    writer.min_length = size;
    if (_PyUnicodeWriter_PrepareUTF8(&writer, writer.min_length) == -1)
        goto onError;

    if (PyUnicode_CheckExact(mapping)) {
        if (charmap_decode_string(s, size, mapping, errors, &writer) < 0)
            goto onError;
    }
    else {
        if (charmap_decode_mapping(s, size, mapping, errors, &writer) < 0)
            goto onError;
    }
    return _PyUnicodeWriter_Finish(&writer);

  onError:
    _PyUnicodeWriter_Dealloc(&writer);
    return NULL;
}

/* Charmap encoding: the lookup table */

/*[clinic input]
class EncodingMap "struct encoding_map *" "&EncodingMapType"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=14e46bbb6c522d22]*/

struct encoding_map {
    PyObject_HEAD
    unsigned char level1[32];
    int count2, count3;
    unsigned char level23[1];
};

/*[clinic input]
EncodingMap.size

Return the size (in bytes) of this object.
[clinic start generated code]*/

static PyObject *
EncodingMap_size_impl(struct encoding_map *self)
/*[clinic end generated code: output=c4c969e4c99342a4 input=004ff13f26bb5366]*/
{
    return PyLong_FromLong((sizeof(*self) - 1) + 16*self->count2 +
                           128*self->count3);
}

static PyMethodDef encoding_map_methods[] = {
    ENCODINGMAP_SIZE_METHODDEF
    {NULL, NULL}
};

static PyTypeObject EncodingMapType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "EncodingMap",
    .tp_basicsize = sizeof(struct encoding_map),
    /* methods */
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_methods = encoding_map_methods,
};

PyObject*
PyUnicode_BuildEncodingMap(PyObject* string)
{
    PyObject *result;
    struct encoding_map *mresult;
    int i;
    int need_dict = 0;
    unsigned char level1[32];
    unsigned char level2[512];
    unsigned char *mlevel1, *mlevel2, *mlevel3;
    int count2 = 0, count3 = 0;
    int kind;
    const void *data;
    int length;
    Py_UCS4 ch;

    if (!PyUnicode_Check(string) || !PyUnicode_GET_LENGTH(string)) {
        PyErr_BadArgument();
        return NULL;
    }
    kind = PyUnicode_KIND(string);
    data = PyUnicode_DATA(string);
    length = (int)Py_MIN(PyUnicode_GET_LENGTH(string), 256);
    memset(level1, 0xFF, sizeof level1);
    memset(level2, 0xFF, sizeof level2);

    /* If there isn't a one-to-one mapping of NULL to \0,
       or if there are non-BMP characters, we need to use
       a mapping dictionary. */
    if (PyUnicode_READ(kind, data, 0) != 0)
        need_dict = 1;
    for (i = 1; i < length; i++) {
        int l1, l2;
        ch = PyUnicode_READ(kind, data, i);
        if (ch == 0 || ch > 0xFFFF) {
            need_dict = 1;
            break;
        }
        if (ch == 0xFFFE)
            /* unmapped character */
            continue;
        l1 = ch >> 11;
        l2 = ch >> 7;
        if (level1[l1] == 0xFF)
            level1[l1] = count2++;
        if (level2[l2] == 0xFF)
            level2[l2] = count3++;
    }

    if (count2 >= 0xFF || count3 >= 0xFF)
        need_dict = 1;

    if (need_dict) {
        PyObject *result = PyDict_New();
        if (!result)
            return NULL;
        for (i = 0; i < length; i++) {
            Py_UCS4 c = PyUnicode_READ(kind, data, i);
            PyObject *key = PyLong_FromLong(c);
            if (key == NULL) {
                Py_DECREF(result);
                return NULL;
            }
            PyObject *value = PyLong_FromLong(i);
            if (value == NULL) {
                Py_DECREF(key);
                Py_DECREF(result);
                return NULL;
            }
            int rc = PyDict_SetItem(result, key, value);
            Py_DECREF(key);
            Py_DECREF(value);
            if (rc < 0) {
                Py_DECREF(result);
                return NULL;
            }
        }
        return result;
    }

    /* Create a three-level trie */
    result = PyObject_Malloc(sizeof(struct encoding_map) +
                             16*count2 + 128*count3 - 1);
    if (!result) {
        return PyErr_NoMemory();
    }

    _PyObject_Init(result, &EncodingMapType);
    mresult = (struct encoding_map*)result;
    mresult->count2 = count2;
    mresult->count3 = count3;
    mlevel1 = mresult->level1;
    mlevel2 = mresult->level23;
    mlevel3 = mresult->level23 + 16*count2;
    memcpy(mlevel1, level1, 32);
    memset(mlevel2, 0xFF, 16*count2);
    memset(mlevel3, 0, 128*count3);
    count3 = 0;
    for (i = 1; i < length; i++) {
        int o1, o2, o3, i2, i3;
        Py_UCS4 ch = PyUnicode_READ(kind, data, i);
        if (ch == 0xFFFE)
            /* unmapped character */
            continue;
        o1 = ch>>11;
        o2 = (ch>>7) & 0xF;
        i2 = 16*mlevel1[o1] + o2;
        if (mlevel2[i2] == 0xFF)
            mlevel2[i2] = count3++;
        o3 = ch & 0x7F;
        i3 = 128*mlevel2[i2] + o3;
        mlevel3[i3] = i;
    }
    return result;
}

static int
encoding_map_lookup(Py_UCS4 c, PyObject *mapping)
{
    struct encoding_map *map = (struct encoding_map*)mapping;
    int l1 = c>>11;
    int l2 = (c>>7) & 0xF;
    int l3 = c & 0x7F;
    int i;

    if (c > 0xFFFF)
        return -1;
    if (c == 0)
        return 0;
    /* level 1*/
    i = map->level1[l1];
    if (i == 0xFF) {
        return -1;
    }
    /* level 2*/
    i = map->level23[16*i+l2];
    if (i == 0xFF) {
        return -1;
    }
    /* level 3 */
    i = map->level23[16*map->count2 + 128*i + l3];
    if (i == 0) {
        return -1;
    }
    return i;
}

/* Lookup the character in the mapping.
   On success, return PyLong, PyBytes or None (if the character can't be found).
   If the result is PyLong, put its value in replace.
   On error, return NULL.
   */
static PyObject *
charmapencode_lookup(Py_UCS4 c, PyObject *mapping, unsigned char *replace)
{
    PyObject *w = PyLong_FromLong((long)c);
    PyObject *x;

    if (w == NULL)
        return NULL;
    int rc = PyMapping_GetOptionalItem(mapping, w, &x);
    Py_DECREF(w);
    if (rc == 0) {
        /* No mapping found means: mapping is undefined. */
        Py_RETURN_NONE;
    }
    if (x == NULL) {
        if (PyErr_ExceptionMatches(PyExc_LookupError)) {
            /* No mapping found means: mapping is undefined. */
            PyErr_Clear();
            Py_RETURN_NONE;
        } else
            return NULL;
    }
    else if (x == Py_None)
        return x;
    else if (PyLong_Check(x)) {
        long value = PyLong_AsLong(x);
        if (value < 0 || value > 255) {
            PyErr_SetString(PyExc_TypeError,
                            "character mapping must be in range(256)");
            Py_DECREF(x);
            return NULL;
        }
        *replace = (unsigned char)value;
        return x;
    }
    else if (PyBytes_Check(x))
        return x;
    else {
        /* wrong return value */
        PyErr_Format(PyExc_TypeError,
                     "character mapping must return integer, bytes or None, not %.400s",
                     Py_TYPE(x)->tp_name);
        Py_DECREF(x);
        return NULL;
    }
}

static int
charmapencode_resize(PyBytesWriter *writer, Py_ssize_t *outpos, Py_ssize_t requiredsize)
{
    Py_ssize_t outsize = PyBytesWriter_GetSize(writer);
    /* exponentially overallocate to minimize reallocations */
    if (requiredsize < 2 * outsize)
        requiredsize = 2 * outsize;
    return PyBytesWriter_Resize(writer, requiredsize);
}

typedef enum charmapencode_result {
    enc_SUCCESS, enc_FAILED, enc_EXCEPTION
} charmapencode_result;
/* lookup the character, put the result in the output string and adjust
   various state variables. Resize the output bytes object if not enough
   space is available. Return a new reference to the object that
   was put in the output buffer, or Py_None, if the mapping was undefined
   (in which case no character was written) or NULL, if a
   reallocation error occurred. The caller must decref the result */
static charmapencode_result
charmapencode_output(Py_UCS4 c, PyObject *mapping,
                     PyBytesWriter *writer, Py_ssize_t *outpos)
{
    PyObject *rep;
    unsigned char replace;
    char *outstart;
    Py_ssize_t outsize = _PyBytesWriter_GetSize(writer);

    if (Py_IS_TYPE(mapping, &EncodingMapType)) {
        int res = encoding_map_lookup(c, mapping);
        Py_ssize_t requiredsize = *outpos+1;
        if (res == -1) {
            return enc_FAILED;
        }

        if (outsize<requiredsize) {
            if (charmapencode_resize(writer, outpos, requiredsize)) {
                return enc_EXCEPTION;
            }
        }
        outstart = _PyBytesWriter_GetData(writer);
        outstart[(*outpos)++] = (char)res;
        return enc_SUCCESS;
    }

    rep = charmapencode_lookup(c, mapping, &replace);
    if (rep==NULL)
        return enc_EXCEPTION;
    else if (rep==Py_None) {
        Py_DECREF(rep);
        return enc_FAILED;
    } else {
        if (PyLong_Check(rep)) {
            Py_ssize_t requiredsize = *outpos+1;
            if (outsize<requiredsize)
                if (charmapencode_resize(writer, outpos, requiredsize)) {
                    Py_DECREF(rep);
                    return enc_EXCEPTION;
                }
            outstart = _PyBytesWriter_GetData(writer);
            outstart[(*outpos)++] = (char)replace;
        }
        else {
            const char *repchars = PyBytes_AS_STRING(rep);
            Py_ssize_t repsize = PyBytes_GET_SIZE(rep);
            Py_ssize_t requiredsize = *outpos+repsize;
            if (outsize<requiredsize)
                if (charmapencode_resize(writer, outpos, requiredsize)) {
                    Py_DECREF(rep);
                    return enc_EXCEPTION;
                }
            outstart = _PyBytesWriter_GetData(writer);
            memcpy(outstart + *outpos, repchars, repsize);
            *outpos += repsize;
        }
    }
    Py_DECREF(rep);
    return enc_SUCCESS;
}

/* handle an error in _PyUnicode_EncodeCharmap()
   Return 0 on success, -1 on error */
static int
charmap_encoding_error(
    PyObject *unicode, unicode_scan *reader, Py_ssize_t *inpos, PyObject *mapping,
    PyObject **exceptionObject,
    _Py_error_handler *error_handler, PyObject **error_handler_obj, const char *errors,
    PyBytesWriter *writer, Py_ssize_t *respos)
{
    PyObject *repunicode = NULL; /* initialize to prevent gcc warning */
    Py_ssize_t size, repsize;
    Py_ssize_t newpos;
    /* startpos for collecting unencodable chars */
    Py_ssize_t collstartpos = *inpos;
    Py_ssize_t collendpos = *inpos+1;
    Py_ssize_t collpos;
    const char *encoding = "charmap";
    const char *reason = "character maps to <undefined>";
    charmapencode_result x;
    Py_UCS4 ch;
    int val;

    size = PyUnicode_GET_LENGTH(unicode);
    unicode_scan replacement = *reader;
    (void)unicode_scan_next(reader, collstartpos);
    /* find all unencodable characters */
    while (collendpos < size) {
        PyObject *rep;
        unsigned char replace;
        unicode_scan next = *reader;
        ch = unicode_scan_next(&next, collendpos);
        if (Py_IS_TYPE(mapping, &EncodingMapType)) {
            val = encoding_map_lookup(ch, mapping);
            if (val != -1)
                break;
            *reader = next;
            ++collendpos;
            continue;
        }

        rep = charmapencode_lookup(ch, mapping, &replace);
        if (rep==NULL)
            return -1;
        else if (rep!=Py_None) {
            Py_DECREF(rep);
            break;
        }
        Py_DECREF(rep);
        *reader = next;
        ++collendpos;
    }
    /* cache callback name lookup
     * (if not done yet, i.e. it's the first error) */
    if (*error_handler == _Py_ERROR_UNKNOWN)
        *error_handler = _Py_GetErrorHandler(errors);

    switch (*error_handler) {
    case _Py_ERROR_STRICT:
        raise_encode_exception(exceptionObject, encoding, unicode, collstartpos, collendpos, reason);
        return -1;

    case _Py_ERROR_REPLACE:
        for (collpos = collstartpos; collpos<collendpos; ++collpos) {
            x = charmapencode_output('?', mapping, writer, respos);
            if (x==enc_EXCEPTION) {
                return -1;
            }
            else if (x==enc_FAILED) {
                raise_encode_exception(exceptionObject, encoding, unicode, collstartpos, collendpos, reason);
                return -1;
            }
        }
        _Py_FALLTHROUGH;
    case _Py_ERROR_IGNORE:
        *inpos = collendpos;
        break;

    case _Py_ERROR_XMLCHARREFREPLACE:
        /* generate replacement (temporarily (mis)uses p) */
        for (collpos = collstartpos; collpos < collendpos; ++collpos) {
            char buffer[2+29+1+1];
            char *cp;
            sprintf(buffer, "&#%d;", (int)unicode_scan_next(&replacement, collpos));
            for (cp = buffer; *cp; ++cp) {
                x = charmapencode_output(*cp, mapping, writer, respos);
                if (x==enc_EXCEPTION)
                    return -1;
                else if (x==enc_FAILED) {
                    raise_encode_exception(exceptionObject, encoding, unicode, collstartpos, collendpos, reason);
                    return -1;
                }
            }
        }
        *inpos = collendpos;
        break;

    default:
        repunicode = unicode_encode_call_errorhandler(errors, error_handler_obj,
                                                      encoding, reason, unicode, exceptionObject,
                                                      collstartpos, collendpos, &newpos);
        if (repunicode == NULL)
            return -1;
        if (PyBytes_Check(repunicode)) {
            /* Directly copy bytes result to output. */
            Py_ssize_t outsize = PyBytesWriter_GetSize(writer);
            Py_ssize_t requiredsize;
            repsize = PyBytes_Size(repunicode);
            requiredsize = *respos + repsize;
            if (requiredsize > outsize)
                /* Make room for all additional bytes. */
                if (charmapencode_resize(writer, respos, requiredsize)) {
                    Py_DECREF(repunicode);
                    return -1;
                }
            memcpy((char*)PyBytesWriter_GetData(writer) + *respos,
                   PyBytes_AsString(repunicode),  repsize);
            *respos += repsize;
            *inpos = newpos;
            Py_DECREF(repunicode);
            break;
        }
        /* generate replacement  */
        Py_ssize_t cursor = 0;
        Py_UCS4 repch;
        while (_PyUnicode_Next(repunicode, &cursor, &repch)) {
            x = charmapencode_output(repch, mapping, writer, respos);
            if (x==enc_EXCEPTION) {
                Py_DECREF(repunicode);
                return -1;
            }
            else if (x==enc_FAILED) {
                Py_DECREF(repunicode);
                raise_encode_exception(exceptionObject, encoding, unicode, collstartpos, collendpos, reason);
                return -1;
            }
        }
        *inpos = newpos;
        Py_DECREF(repunicode);
    }
    if (*inpos != collendpos) {
        unicode_scan_seek(reader, unicode, *inpos);
    }
    return 0;
}

PyObject *
_PyUnicode_EncodeCharmap(PyObject *unicode,
                         PyObject *mapping,
                         const char *errors)
{
    /* Default to Latin-1 */
    if (mapping == NULL) {
        return unicode_encode_ucs1(unicode, errors, 256);
    }

    Py_ssize_t size = PyUnicode_GET_LENGTH(unicode);
    if (size == 0) {
        return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);
    }
    unicode_scan reader;
    unicode_scan_init(&reader, unicode);

    PyObject *error_handler_obj = NULL;
    PyObject *exc = NULL;

    /* output object */
    PyBytesWriter *writer;
    /* allocate enough for a simple encoding without
       replacements, if we need more, we'll resize */
    writer = PyBytesWriter_Create(size);
    if (writer == NULL) {
        goto onError;
    }

    /* current input position */
    Py_ssize_t inpos = 0;
    /* current output position */
    Py_ssize_t respos = 0;
    _Py_error_handler error_handler = _Py_ERROR_UNKNOWN;

    if (Py_IS_TYPE(mapping, &EncodingMapType)) {
        char *outstart = _PyBytesWriter_GetData(writer);
        Py_ssize_t outsize = _PyBytesWriter_GetSize(writer);

        while (inpos<size) {
            unicode_scan next = reader;
            Py_UCS4 ch = unicode_scan_next(&next, inpos);

            /* try to encode it */
            int res = encoding_map_lookup(ch, mapping);
            Py_ssize_t requiredsize = respos+1;
            if (res == -1) {
                goto enc_FAILED;
            }

            if (outsize<requiredsize) {
                if (charmapencode_resize(writer, &respos, requiredsize)) {
                    goto onError;
                }
                outstart = _PyBytesWriter_GetData(writer);
                outsize = _PyBytesWriter_GetSize(writer);
            }
            outstart[respos++] = (char)res;

            /* done with this character => adjust input position */
            reader = next;
            ++inpos;
            continue;

enc_FAILED:
            if (charmap_encoding_error(unicode, &reader, &inpos, mapping,
                                       &exc,
                                       &error_handler, &error_handler_obj, errors,
                                       writer, &respos)) {
                goto onError;
            }
            outstart = _PyBytesWriter_GetData(writer);
            outsize = _PyBytesWriter_GetSize(writer);
        }
    }
    else {
        while (inpos<size) {
            unicode_scan next = reader;
            Py_UCS4 ch = unicode_scan_next(&next, inpos);
            /* try to encode it */
            charmapencode_result x = charmapencode_output(ch, mapping, writer, &respos);
            if (x==enc_EXCEPTION) { /* error */
                goto onError;
            }
            if (x==enc_FAILED) { /* unencodable character */
                if (charmap_encoding_error(unicode, &reader, &inpos, mapping,
                                           &exc,
                                           &error_handler, &error_handler_obj, errors,
                                           writer, &respos)) {
                    goto onError;
                }
            }
            else {
                /* done with this character => adjust input position */
                reader = next;
                ++inpos;
            }
        }
    }

    Py_XDECREF(exc);
    Py_XDECREF(error_handler_obj);

    /* Resize if we allocated too much */
    return PyBytesWriter_FinishWithSize(writer, respos);

  onError:
    PyBytesWriter_Discard(writer);
    Py_XDECREF(exc);
    Py_XDECREF(error_handler_obj);
    return NULL;
}

PyObject *
PyUnicode_AsCharmapString(PyObject *unicode,
                          PyObject *mapping)
{
    if (!PyUnicode_Check(unicode) || mapping == NULL) {
        PyErr_BadArgument();
        return NULL;
    }
    return _PyUnicode_EncodeCharmap(unicode, mapping, NULL);
}

/* create or adjust a UnicodeTranslateError */
static void
make_translate_exception(PyObject **exceptionObject,
                         PyObject *unicode,
                         Py_ssize_t startpos, Py_ssize_t endpos,
                         const char *reason)
{
    if (*exceptionObject == NULL) {
        *exceptionObject = _PyUnicodeTranslateError_Create(
            unicode, startpos, endpos, reason);
    }
    else {
        if (PyUnicodeTranslateError_SetStart(*exceptionObject, startpos))
            goto onError;
        if (PyUnicodeTranslateError_SetEnd(*exceptionObject, endpos))
            goto onError;
        if (PyUnicodeTranslateError_SetReason(*exceptionObject, reason))
            goto onError;
        return;
      onError:
        Py_CLEAR(*exceptionObject);
    }
}

/* error handling callback helper:
   build arguments, call the callback and check the arguments,
   put the result into newpos and return the replacement string, which
   has to be freed by the caller */
static PyObject *
unicode_translate_call_errorhandler(const char *errors,
                                    PyObject **errorHandler,
                                    const char *reason,
                                    PyObject *unicode, PyObject **exceptionObject,
                                    Py_ssize_t startpos, Py_ssize_t endpos,
                                    Py_ssize_t *newpos)
{
    static const char *argparse = "Un;translating error handler must return (str, int) tuple";

    Py_ssize_t i_newpos;
    PyObject *restuple;
    PyObject *resunicode;

    if (*errorHandler == NULL) {
        *errorHandler = PyCodec_LookupError(errors);
        if (*errorHandler == NULL)
            return NULL;
    }

    make_translate_exception(exceptionObject,
                             unicode, startpos, endpos, reason);
    if (*exceptionObject == NULL)
        return NULL;

    restuple = PyObject_CallOneArg(*errorHandler, *exceptionObject);
    if (restuple == NULL)
        return NULL;
    if (!PyTuple_Check(restuple)) {
        PyErr_SetString(PyExc_TypeError, &argparse[3]);
        Py_DECREF(restuple);
        return NULL;
    }
    if (!PyArg_ParseTuple(restuple, argparse,
                          &resunicode, &i_newpos)) {
        Py_DECREF(restuple);
        return NULL;
    }
    if (i_newpos<0)
        *newpos = PyUnicode_GET_LENGTH(unicode)+i_newpos;
    else
        *newpos = i_newpos;
    if (*newpos<0 || *newpos>PyUnicode_GET_LENGTH(unicode)) {
        PyErr_Format(PyExc_IndexError, "position %zd from error handler out of bounds", *newpos);
        Py_DECREF(restuple);
        return NULL;
    }
    Py_INCREF(resunicode);
    Py_DECREF(restuple);
    return resunicode;
}

/* Lookup the character ch in the mapping and put the result in result,
   which must be decrefed by the caller.
   The result can be PyLong, PyUnicode, None or NULL.
   If the result is PyLong, put its value in replace.
   Return 0 on success, -1 on error */
static int
charmaptranslate_lookup(Py_UCS4 c, PyObject *mapping, PyObject **result, Py_UCS4 *replace)
{
    PyObject *w = PyLong_FromLong((long)c);
    PyObject *x;

    if (w == NULL)
        return -1;
    int rc = PyMapping_GetOptionalItem(mapping, w, &x);
    Py_DECREF(w);
    if (rc == 0) {
        /* No mapping found means: use 1:1 mapping. */
        *result = NULL;
        return 0;
    }
    if (x == NULL) {
        if (PyErr_ExceptionMatches(PyExc_LookupError)) {
            /* No mapping found means: use 1:1 mapping. */
            PyErr_Clear();
            *result = NULL;
            return 0;
        } else
            return -1;
    }
    else if (x == Py_None) {
        *result = x;
        return 0;
    }
    else if (PyLong_Check(x)) {
        long value = PyLong_AsLong(x);
        if (value < 0 || value > MAX_UNICODE) {
            PyErr_Format(PyExc_ValueError,
                         "character mapping must be in range(0x%lx)",
                         (unsigned long)MAX_UNICODE + 1);
            Py_DECREF(x);
            return -1;
        }
        *result = x;
        *replace = (Py_UCS4)value;
        return 0;
    }
    else if (PyUnicode_Check(x)) {
        *result = x;
        return 0;
    }
    else {
        /* wrong return value */
        PyErr_SetString(PyExc_TypeError,
                        "character mapping must return integer, None or str");
        Py_DECREF(x);
        return -1;
    }
}

/* lookup the character, write the result into the writer.
   Return 1 if the result was written into the writer, return 0 if the mapping
   was undefined, raise an exception return -1 on error. */
static int
charmaptranslate_output(Py_UCS4 ch, PyObject *mapping,
                        _PyUnicodeWriter *writer)
{
    PyObject *item;
    Py_UCS4 replace;

    if (charmaptranslate_lookup(ch, mapping, &item, &replace))
        return -1;

    if (item == NULL) {
        /* not found => default to 1:1 mapping */
        if (_PyUnicodeWriter_WriteCharInline(writer, ch) < 0) {
            return -1;
        }
        return 1;
    }

    if (item == Py_None) {
        Py_DECREF(item);
        return 0;
    }

    if (PyLong_Check(item)) {
        if (_PyUnicodeWriter_WriteCharInline(writer, replace) < 0) {
            Py_DECREF(item);
            return -1;
        }
        Py_DECREF(item);
        return 1;
    }

    if (!PyUnicode_Check(item)) {
        Py_DECREF(item);
        return -1;
    }

    if (_PyUnicodeWriter_WriteStr(writer, item) < 0) {
        Py_DECREF(item);
        return -1;
    }

    Py_DECREF(item);
    return 1;
}

static int
unicode_fast_translate_lookup(PyObject *mapping, Py_UCS1 ch,
                              Py_UCS1 *translate)
{
    PyObject *item = NULL;
    Py_UCS4 replace;
    int ret = 0;

    if (charmaptranslate_lookup(ch, mapping, &item, &replace)) {
        return -1;
    }

    if (item == Py_None) {
        /* deletion */
        translate[ch] = 0xfe;
    }
    else if (item == NULL) {
        /* not found => default to 1:1 mapping */
        translate[ch] = ch;
        return 1;
    }
    else if (PyLong_Check(item)) {
        if (replace > 127) {
            /* invalid character or character outside ASCII:
               skip the fast translate */
            goto exit;
        }
        translate[ch] = (Py_UCS1)replace;
    }
    else if (PyUnicode_Check(item)) {
        if (PyUnicode_GET_LENGTH(item) != 1)
            goto exit;

        replace = PyUnicode_READ_CHAR(item, 0);
        if (replace > 127)
            goto exit;
        translate[ch] = (Py_UCS1)replace;
    }
    else {
        /* not None, NULL, long or unicode */
        goto exit;
    }
    ret = 1;

  exit:
    Py_DECREF(item);
    return ret;
}

/* Fast path for ascii => ascii translation. Return 1 if the whole string
   was translated into writer, return 0 if the input string was partially
   translated into writer, raise an exception and return -1 on error. */
static int
unicode_fast_translate(PyObject *input, PyObject *mapping,
                       _PyUnicodeWriter *writer, int ignore,
                       Py_ssize_t *input_pos)
{
    Py_UCS1 ascii_table[128], ch, ch2;
    Py_ssize_t len;
    const Py_UCS1 *in, *end;
    Py_UCS1 *out;
    int res = 0;

    len = PyUnicode_GET_LENGTH(input);

    memset(ascii_table, 0xff, 128);

    in = PyUnicode_1BYTE_DATA(input);
    end = in + len;

    out = (Py_UCS1 *)_PyUnicodeWriter_UTF8Data(writer);
    Py_UCS1 *out_start = out;

    for (; in < end; in++) {
        ch = *in;
        ch2 = ascii_table[ch];
        if (ch2 == 0xff) {
            int translate = unicode_fast_translate_lookup(mapping, ch,
                                                          ascii_table);
            if (translate < 0)
                return -1;
            if (translate == 0)
                goto exit;
            ch2 = ascii_table[ch];
        }
        if (ch2 == 0xfe) {
            if (ignore)
                continue;
            goto exit;
        }
        assert(ch2 < 128);
        *out = ch2;
        out++;
    }
    res = 1;

exit:
    _PyUnicodeWriter_AdvanceUTF8(writer, out - out_start, out - out_start);
    *input_pos = in - PyUnicode_1BYTE_DATA(input);
    return res;
}

static PyObject *
_PyUnicode_TranslateCharmap(PyObject *input,
                            PyObject *mapping,
                            const char *errors)
{
    /* input object */
    Py_ssize_t size, i;
    /* output buffer */
    _PyUnicodeWriter writer;
    /* error handler */
    const char *reason = "character maps to <undefined>";
    PyObject *errorHandler = NULL;
    PyObject *exc = NULL;
    int ignore;
    int res;

    if (mapping == NULL) {
        PyErr_BadArgument();
        return NULL;
    }

    size = PyUnicode_GET_LENGTH(input);

    if (size == 0)
        return PyUnicode_FromObject(input);

    /* allocate enough for a simple 1:1 translation without
       replacements, if we need more, we'll resize */
    _PyUnicodeWriter_Init(&writer);
    if (_PyUnicodeWriter_PrepareUTF8(&writer, size) == -1)
        goto onError;

    ignore = (errors != NULL && strcmp(errors, "ignore") == 0);

    if (PyUnicode_IS_ASCII(input)) {
        res = unicode_fast_translate(input, mapping, &writer, ignore, &i);
        if (res < 0) {
            _PyUnicodeWriter_Dealloc(&writer);
            return NULL;
        }
        if (res == 1)
            return _PyUnicodeWriter_Finish(&writer);
    }
    else {
        i = 0;
    }

    unicode_scan reader;
    unicode_scan_init(&reader, input);
    while (i<size) {
        /* try to encode it */
        int translate;
        PyObject *repunicode = NULL; /* initialize to prevent gcc warning */
        Py_ssize_t newpos;
        /* startpos for collecting untranslatable chars */
        Py_ssize_t collstart;
        Py_ssize_t collend;
        Py_UCS4 ch;

        ch = unicode_scan_next(&reader, i);
        translate = charmaptranslate_output(ch, mapping, &writer);
        if (translate < 0)
            goto onError;

        if (translate != 0) {
            /* it worked => adjust input pointer */
            ++i;
            continue;
        }

        /* untranslatable character */
        collstart = i;
        collend = i+1;

        /* find all untranslatable characters */
        while (collend < size) {
            PyObject *x;
            Py_UCS4 replace;
            unicode_scan next = reader;
            ch = unicode_scan_next(&next, collend);
            if (charmaptranslate_lookup(ch, mapping, &x, &replace))
                goto onError;
            Py_XDECREF(x);
            if (x != Py_None)
                break;
            reader = next;
            ++collend;
        }

        if (ignore) {
            i = collend;
        }
        else {
            repunicode = unicode_translate_call_errorhandler(errors, &errorHandler,
                                                             reason, input, &exc,
                                                             collstart, collend, &newpos);
            if (repunicode == NULL)
                goto onError;
            if (_PyUnicodeWriter_WriteStr(&writer, repunicode) < 0) {
                Py_DECREF(repunicode);
                goto onError;
            }
            Py_DECREF(repunicode);
            if (newpos != collend) {
                unicode_scan_seek(&reader, input, newpos);
            }
            i = newpos;
        }
    }
    Py_XDECREF(exc);
    Py_XDECREF(errorHandler);
    return _PyUnicodeWriter_Finish(&writer);

  onError:
    _PyUnicodeWriter_Dealloc(&writer);
    Py_XDECREF(exc);
    Py_XDECREF(errorHandler);
    return NULL;
}

PyObject *
PyUnicode_Translate(PyObject *str,
                    PyObject *mapping,
                    const char *errors)
{
    if (ensure_unicode(str) < 0)
        return NULL;
    return _PyUnicode_TranslateCharmap(str, mapping, errors);
}

PyObject *
_PyUnicode_TransformDecimalAndSpaceToASCII(PyObject *unicode)
{
    if (!PyUnicode_Check(unicode)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    if (PyUnicode_IS_ASCII(unicode)) {
        /* If the string is already ASCII, just return the same string */
        return Py_NewRef(unicode);
    }

    Py_ssize_t len = PyUnicode_GET_LENGTH(unicode);
    PyObject *result = PyUnicode_New(len, 127);
    if (result == NULL) {
        return NULL;
    }

    Py_UCS1 *out = PyUnicode_1BYTE_DATA(result);
    unicode_scan reader;
    unicode_scan_init(&reader, unicode);
    Py_ssize_t i;
    for (i = 0; i < len; ++i) {
        Py_UCS4 ch = unicode_scan_next(&reader, i);
        if (ch < 127) {
            out[i] = ch;
        }
        else if (Py_UNICODE_ISSPACE(ch)) {
            out[i] = ' ';
        }
        else {
            int decimal = Py_UNICODE_TODECIMAL(ch);
            if (decimal < 0) {
                out[i] = '?';
                out[i+1] = '\0';
                _PyUnicode_LENGTH(result) = i + 1;
                break;
            }
            out[i] = '0' + decimal;
        }
    }

    assert(_PyUnicode_CheckConsistency(result, 1));
    return result;
}

/* --- Helpers ------------------------------------------------------------ */

/* helper macro to fixup start/end slice values */
#define ADJUST_INDICES(start, end, len) \
    do {                                \
        if (end > len) {                \
            end = len;                  \
        }                               \
        else if (end < 0) {             \
            end += len;                 \
            if (end < 0) {              \
                end = 0;                \
            }                           \
        }                               \
        if (start < 0) {                \
            start += len;               \
            if (start < 0) {            \
                start = 0;              \
            }                           \
        }                               \
    } while (0)

static Py_ssize_t
any_find_slice(PyObject* s1, PyObject* s2,
               Py_ssize_t start,
               Py_ssize_t end,
               int direction)
{
    Py_ssize_t length = PyUnicode_GET_LENGTH(s1);
    ADJUST_INDICES(start, end, length);
    if (unicode_cannot_contain(s1, s2) ||
        end - start < PyUnicode_GET_LENGTH(s2)) {
        return -1;
    }
    if (PyUnicode_GET_LENGTH(s2) == 0) {
        return direction > 0 ? start : end;
    }
    s1 = unicode_utf8_holder(s1);
    if (s1 == NULL) {
        return -2;
    }
    _PyUnicodeUTF8View views[2];
    if (unicode_utf8_pair_init(views, s1, s2) < 0) {
        return -2;
    }
    const Py_UCS1 *begin = unicode_utf8_at(
        s1, views[0].data, views[0].size, length, start);
    const Py_UCS1 *stop = unicode_utf8_at(
        s1, views[0].data, views[0].size, length, end);
    Py_ssize_t pos = direction > 0
        ? utf8lib_find(begin, stop - begin, (const Py_UCS1 *)views[1].data,
                       views[1].size, 0)
        : utf8lib_rfind(begin, stop - begin, (const Py_UCS1 *)views[1].data,
                        views[1].size, 0);
    if (pos >= 0) {
        /* Convert only the return value back to a character offset. */
        if (views[0].size == length) {
            pos += start;
        }
        else if (pos <= 4 * UNICODE_INDEX_NEAR) {
            pos = start + unicode_utf8_count(begin, begin + pos);
        }
        else if (stop - begin - pos <= 4 * UNICODE_INDEX_NEAR) {
            pos = end - unicode_utf8_count(begin + pos, stop);
        }
        else {
            pos = unicode_utf8_charpos(
                s1, (begin - (const Py_UCS1 *)views[0].data) + pos);
        }
    }
    unicode_utf8_views_clear(views, 2);
    return pos;
}


Py_ssize_t
PyUnicode_Count(PyObject *str,
                PyObject *substr,
                Py_ssize_t start,
                Py_ssize_t end)
{
    if (ensure_unicode(str) < 0 || ensure_unicode(substr) < 0)
        return -1;

    return unicode_count_impl(str, substr, start, end);
}

Py_ssize_t
PyUnicode_Find(PyObject *str,
               PyObject *substr,
               Py_ssize_t start,
               Py_ssize_t end,
               int direction)
{
    if (ensure_unicode(str) < 0 || ensure_unicode(substr) < 0)
        return -2;

    return any_find_slice(str, substr, start, end, direction);
}

Py_ssize_t
PyUnicode_FindChar(PyObject *str, Py_UCS4 ch,
                   Py_ssize_t start, Py_ssize_t end,
                   int direction)
{
    int kind;
    Py_ssize_t len, result;
    len = PyUnicode_GET_LENGTH(str);
    ADJUST_INDICES(start, end, len);
    if (end - start < 1)
        return -1;
    if (_PyASCIIObject_CAST(str)->state.utf8_storage &&
        !PyUnicode_IS_ASCII(str)) {
        /* Search the UTF-8 data for the encoded character. */
        if (ch > PyUnicode_MAX_CHAR_VALUE(str)) {
            return -1;
        }
        unsigned char needle[4];
        Py_ssize_t width = _PyUnicode_WriteUTF8Char(needle, ch) - needle;
        const Py_UCS1 *data = (const Py_UCS1 *)unicode_utf8_data(str);
        Py_ssize_t begin = unicode_utf8_offset(str, start);
        Py_ssize_t stop = unicode_utf8_offset(str, end);
        result = direction > 0
            ? utf8lib_find(data + begin, stop - begin, needle, width, 0)
            : utf8lib_rfind(data + begin, stop - begin, needle, width, 0);
        return result < 0 ? -1 : unicode_utf8_charpos(str, begin + result);
    }
    kind = PyUnicode_KIND(str);
    result = findchar(PyUnicode_1BYTE_DATA(str) + kind*start,
                      kind, end-start, ch, direction);
    if (result == -1)
        return -1;
    else
        return start + result;
}

static int
tailmatch(PyObject *self,
          PyObject *substring,
          Py_ssize_t start,
          Py_ssize_t end,
          int direction)
{
    Py_ssize_t length = PyUnicode_GET_LENGTH(self);
    ADJUST_INDICES(start, end, length);
    if (unicode_cannot_contain(self, substring) ||
        end - start < PyUnicode_GET_LENGTH(substring)) {
        return 0;
    }
    if (PyUnicode_GET_LENGTH(substring) == 0) {
        return 1;
    }
    Py_ssize_t size = 0, subsize = 0;
    const char *data = _PyUnicode_GetPrimaryUTF8(self, &size);
    const char *subdata = _PyUnicode_GetPrimaryUTF8(substring, &subsize);
    if (data != NULL && subdata != NULL) {
        const unsigned char *edge = unicode_utf8_at(
            self, data, size, length, direction > 0 ? end : start);
        Py_ssize_t available = direction > 0
            ? edge - (const unsigned char *)data
            : (const unsigned char *)data + size - edge;
        if (available < subsize) {
            return 0;
        }
        if (direction > 0) {
            edge -= subsize;
        }
        if (edge[0] != (unsigned char)subdata[0]) {
            return 0;
        }
        const unsigned char *tail = edge + subsize;
        const unsigned char *subtail = (const unsigned char *)subdata + subsize;
        /* edge + subsize need not be a character boundary on a mismatch.
           Compare the final bytes first; decode only the valid needle tail. */
        const unsigned char *sub_last = subtail;
        (void)unicode_utf8_prev(&sub_last);
        Py_ssize_t width = subtail - sub_last;
        if (memcmp(tail - width, sub_last, width) != 0) {
            return 0;
        }
        return memcmp(edge, subdata, subsize) == 0;
    }
    /* An FSR-primary operand: compare the code points, the last one first. */
    Py_ssize_t sublength = PyUnicode_GET_LENGTH(substring);
    Py_ssize_t offset = direction > 0 ? end - sublength : start;
    if (PyUnicode_READ_CHAR(self, offset + sublength - 1) !=
        PyUnicode_READ_CHAR(substring, sublength - 1)) {
        return 0;
    }
    unicode_scan reader, subreader;
    unicode_scan_init(&reader, self);
    unicode_scan_init(&subreader, substring);
    if (reader.data != NULL && subreader.data != NULL &&
        reader.kind == subreader.kind) {
        return memcmp((const char *)reader.data + offset * reader.kind,
                      subreader.data, sublength * reader.kind) == 0;
    }
    if (reader.data == NULL) {
        reader.utf8 = unicode_utf8_at(self, data, size, length, offset);
    }
    for (Py_ssize_t i = 0; i < sublength; i++) {
        if (unicode_scan_next(&reader, offset + i) !=
            unicode_scan_next(&subreader, i)) {
            return 0;
        }
    }
    return 1;
}

Py_ssize_t
PyUnicode_Tailmatch(PyObject *str,
                    PyObject *substr,
                    Py_ssize_t start,
                    Py_ssize_t end,
                    int direction)
{
    if (ensure_unicode(str) < 0 || ensure_unicode(substr) < 0)
        return -1;

    return tailmatch(str, substr, start, end, direction);
}

static PyObject *
ascii_upper_or_lower(PyObject *self, int lower)
{
    Py_ssize_t len = PyUnicode_GET_LENGTH(self);
    const char *data = PyUnicode_DATA(self);
    char *resdata;
    PyObject *res;

    res = PyUnicode_New(len, 127);
    if (res == NULL)
        return NULL;
    resdata = PyUnicode_DATA(res);
    if (lower)
        _Py_bytes_lower(resdata, data, len);
    else
        _Py_bytes_upper(resdata, data, len);
    return res;
}

/* All storage representations share the full mapping tables and loop. */
typedef enum {
    UNICODE_CASE_UPPER, UNICODE_CASE_LOWER, UNICODE_CASE_TITLE,
    UNICODE_CASE_CAPITALIZE, UNICODE_CASE_SWAP, UNICODE_CASE_FOLD
} unicode_case_mode;

static Py_UCS4
handle_capital_sigma(unicode_scan reader, Py_ssize_t index, Py_ssize_t length)
{
    /* Final_Sigma ignores case-ignorable characters on either side. The
       reader is positioned just after the current character. */
    unicode_scan before = reader;
    if (before.data == NULL) {
        before.utf8 -= 2;  /* U+03A3 occupies two UTF-8 bytes. */
    }
    int final_sigma = 0;
    for (Py_ssize_t i = index; i > 0;) {
        Py_UCS4 ch = unicode_scan_prev(&before, --i);
        if (!_PyUnicode_IsCaseIgnorable(ch)) {
            final_sigma = _PyUnicode_IsCased(ch);
            break;
        }
    }
    if (final_sigma) {
        for (Py_ssize_t i = index + 1; i < length; i++) {
            Py_UCS4 ch = unicode_scan_next(&reader, i);
            if (!_PyUnicode_IsCaseIgnorable(ch)) {
                final_sigma = !_PyUnicode_IsCased(ch);
                break;
            }
        }
    }
    return final_sigma ? 0x3c2 : 0x3c3;
}

/* Kana, CJK ideographs, Hangul syllables, surrogates and private use
   characters have no case and no case mapping.  These are U+3000-U+9FFF and
   U+AC00-U+EFFF: three bytes that start with 0xE3-0xEE, without U+A000-U+ABFF
   (0xEA 0x80-0xAF), which has cased letters. */
static inline int
utf8_is_caseless(const unsigned char *p)
{
    return 0xe3 <= p[0] && p[0] <= 0xee && (p[0] != 0xea || p[1] >= 0xb0);
}

static PyObject *
case_operation(PyObject *self, unicode_case_mode mode)
{
    Py_ssize_t length = PyUnicode_GET_LENGTH(self);
    /* Full mappings contain at most three code points, each at most four bytes. */
    if (length > PY_SSIZE_T_MAX / 12) {
        PyErr_SetString(PyExc_OverflowError, "string is too long");
        return NULL;
    }
    unsigned char *buffer = PyMem_Malloc(12 * length);
    if (buffer == NULL) {
        return PyErr_NoMemory();
    }
    unsigned char *out = buffer;
    unicode_scan reader;
    unicode_scan_init(&reader, self);
    Py_ssize_t result_length = 0;
    int previous_is_cased = 0;
    for (Py_ssize_t index = 0; index < length; index++) {
        Py_UCS4 ch = unicode_scan_next(&reader, index), mapped[3];
        int count;
        if (ch < 128) {
            /* ASCII has no special mapping and is its own case folding. */
            int upper = mode == UNICODE_CASE_UPPER ||
                (mode == UNICODE_CASE_SWAP && Py_ISLOWER(ch)) ||
                (mode == UNICODE_CASE_TITLE && !previous_is_cased) ||
                (mode == UNICODE_CASE_CAPITALIZE && index == 0);
            *out++ = upper ? Py_TOUPPER(ch) : Py_TOLOWER(ch);
            previous_is_cased = Py_ISALPHA(ch);
            result_length++;
            continue;
        }
        if (reader.data == NULL && 0x800 <= ch && ch < 0x10000
            && utf8_is_caseless(reader.utf8 - 3)) {
            /* Copy this character and the caseless ones after it without
               decoding them. */
            const unsigned char *p = reader.utf8 - 3;
            do {
                memcpy(out, p, 3);
                out += 3;
                p += 3;
            } while (utf8_is_caseless(p));
            Py_ssize_t count = (p - reader.utf8) / 3 + 1;
            reader.utf8 = p;
            index += count - 1;
            result_length += count;
            previous_is_cased = 0;
            continue;
        }
        if (mode == UNICODE_CASE_FOLD) {
            count = _PyUnicode_ToFoldedFull(ch, mapped);
        }
        else if (mode == UNICODE_CASE_UPPER ||
                 (mode == UNICODE_CASE_SWAP && Py_UNICODE_ISLOWER(ch))) {
            count = _PyUnicode_ToUpperFull(ch, mapped);
        }
        else if ((mode == UNICODE_CASE_TITLE && !previous_is_cased) ||
                 (mode == UNICODE_CASE_CAPITALIZE && index == 0)) {
            count = _PyUnicode_ToTitleFull(ch, mapped);
        }
        else if (mode == UNICODE_CASE_SWAP && !Py_UNICODE_ISUPPER(ch)) {
            count = 1;
            mapped[0] = ch;
        }
        else if (ch == 0x3a3) {
            mapped[0] = handle_capital_sigma(reader, index, length);
            count = 1;
        }
        else {
            count = _PyUnicode_ToLowerFull(ch, mapped);
        }
        for (int i = 0; i < count; i++) {
            out = _PyUnicode_WriteUTF8Char(out, mapped[i]);
        }
        result_length += count;
        if (mode == UNICODE_CASE_TITLE) {
            previous_is_cased = _PyUnicode_IsCased(ch);
        }
    }
    PyObject *result = _PyUnicode_FromValidatedUTF8(
        (const char *)buffer, out - buffer, result_length);
    PyMem_Free(buffer);
    return result;
}

PyObject *
PyUnicode_Join(PyObject *separator, PyObject *seq)
{
    PyObject *res;
    PyObject *fseq;
    Py_ssize_t seqlen;
    PyObject **items;

    fseq = PySequence_Fast(seq, "can only join an iterable");
    if (fseq == NULL) {
        return NULL;
    }

    Py_BEGIN_CRITICAL_SECTION_SEQUENCE_FAST(seq);

    items = PySequence_Fast_ITEMS(fseq);
    seqlen = PySequence_Fast_GET_SIZE(fseq);
    res = _PyUnicode_JoinArray(separator, items, seqlen);

    Py_END_CRITICAL_SECTION_SEQUENCE_FAST();

    Py_DECREF(fseq);
    return res;
}

/* Collect canonical metadata and the byte count together, without allocating
   temporary encodings for FSR-only operands. */
static int
unicode_join_info(PyObject *str, Py_ssize_t *size, Py_UCS4 *maxchar,
                  int *surrogates)
{
    if (unicode_existing_utf8(str, size) != NULL) {
        Py_UCS4 actual_max = unicode_utf8_metadata(str, surrogates);
        *maxchar = Py_MAX(*maxchar, actual_max);
        return 0;
    }
    unicode_scan reader;
    unicode_scan_init(&reader, str);
    *size = 0;
    for (Py_ssize_t i = 0; i < PyUnicode_GET_LENGTH(str); i++) {
        Py_UCS4 ch = unicode_scan_next(&reader, i);
        int width = ch < 0x80 ? 1 : ch < 0x800 ? 2 : ch < 0x10000 ? 3 : 4;
        if (*size > PY_SSIZE_T_MAX - width) {
            return -1;
        }
        *size += width;
        *maxchar = Py_MAX(*maxchar, ch);
        *surrogates |= Py_UNICODE_IS_SURROGATE(ch);
    }
    return 0;
}

static inline char *
unicode_join_copy(char *out, PyObject *str)
{
    Py_ssize_t size;
    const char *data = unicode_existing_utf8(str, &size);
    if (data != NULL) {
        memcpy(out, data, size);
        return out + size;
    }
    unicode_scan reader;
    unicode_scan_init(&reader, str);
    for (Py_ssize_t i = 0; i < PyUnicode_GET_LENGTH(str); i++) {
        out = (char *)_PyUnicode_WriteUTF8Char((unsigned char *)out,
                                        unicode_scan_next(&reader, i));
    }
    return out;
}

PyObject *
_PyUnicode_JoinArray(PyObject *separator, PyObject *const *items, Py_ssize_t seqlen)
{
    if (seqlen == 0) {
        _Py_RETURN_UNICODE_EMPTY();
    }
    if (seqlen == 1 && PyUnicode_CheckExact(items[0])) {
        return Py_NewRef(items[0]);
    }
    if (seqlen > 1 && separator != NULL && !PyUnicode_Check(separator)) {
        PyErr_Format(PyExc_TypeError, "separator: expected str instance, %.80s found",
                     Py_TYPE(separator)->tp_name);
        return NULL;
    }
    Py_ssize_t seplen = 0, sepsize = 0, length = 0, size = 0;
    const char *sepdata = "";
    Py_UCS4 maxchar = 127;
    int surrogates = 0, all_ascii = 1;
    if (seqlen > 1) {
        if (separator == NULL) {
            sepdata = " ";
            sepsize = seplen = 1;
        }
        else {
            seplen = PyUnicode_GET_LENGTH(separator);
            all_ascii = PyUnicode_IS_ASCII(separator);
            if (unicode_join_info(separator, &sepsize, &maxchar, &surrogates) < 0) {
                goto overflow;
            }
            sepdata = unicode_existing_utf8(separator, NULL);
        }
    }
    for (Py_ssize_t i = 0; i < seqlen; i++) {
        PyObject *item = items[i];
        if (!PyUnicode_Check(item)) {
            PyErr_Format(PyExc_TypeError,
                         "sequence item %zd: expected str instance, %.80s found",
                         i, Py_TYPE(item)->tp_name);
            return NULL;
        }
        Py_ssize_t itemsize;
        if (PyUnicode_IS_ASCII(item)) {
            itemsize = PyUnicode_GET_LENGTH(item);
        }
        else if (_PyASCIIObject_CAST(item)->state.utf8_storage) {
            /* As unicode_join_info(), without a call for the usual item. */
            all_ascii = 0;
            itemsize = _PyCompactUnicodeObject_CAST(item)->utf8_length;
            maxchar = Py_MAX(maxchar, PyUnicode_MAX_CHAR_VALUE(item));
            surrogates |= _PyASCIIObject_CAST(item)->state.has_surrogates;
        }
        else {
            all_ascii = 0;
            if (unicode_join_info(item, &itemsize, &maxchar, &surrogates) < 0) {
                goto overflow;
            }
        }
        Py_ssize_t extra = i == 0 ? 0 : sepsize;
        if (itemsize > PY_SSIZE_T_MAX - size ||
            extra > PY_SSIZE_T_MAX - size - itemsize) {
            goto overflow;
        }
        size += itemsize + extra;
        /* Every code point occupies at least one byte, so the byte-size
           check also bounds this sum. */
        length += PyUnicode_GET_LENGTH(item) + (i == 0 ? 0 : seplen);
    }
    char *out;
    PyObject *result = unicode_new_utf8(size, length, maxchar, surrogates, &out);
    if (result == NULL) {
        return NULL;
    }
    if (all_ascii) {
        for (Py_ssize_t i = 0; i < seqlen; i++) {
            if (i != 0 && sepsize != 0) {
                memcpy(out, sepdata, sepsize);
                out += sepsize;
            }
            Py_ssize_t itemsize = PyUnicode_GET_LENGTH(items[i]);
            memcpy(out, PyUnicode_1BYTE_DATA(items[i]), itemsize);
            out += itemsize;
        }
        return length < 2 ? unicode_result(result) : result;
    }
    for (Py_ssize_t i = 0; i < seqlen; i++) {
        if (i != 0 && sepsize != 0) {
            if (sepdata == NULL) {
                /* Encode an FSR separator once into the result itself;
                   subsequent separators can copy these bytes. */
                sepdata = out;
                out = unicode_join_copy(out, separator);
            }
            else {
                memcpy(out, sepdata, sepsize);
                out += sepsize;
            }
        }
        out = unicode_join_copy(out, items[i]);
    }
    return length < 2 ? unicode_result(result) : result;

overflow:
    PyErr_SetString(PyExc_OverflowError,
                    "join() result is too long for a Python string");
    return NULL;
}

Py_ssize_t
PyUnicode_Fill(PyObject *unicode, Py_ssize_t start, Py_ssize_t length,
               Py_UCS4 fill_char)
{
    Py_ssize_t maxlen;

    if (!PyUnicode_Check(unicode)) {
        PyErr_BadInternalCall();
        return -1;
    }
    if (unicode_check_modifiable(unicode))
        return -1;

    if (start < 0) {
        PyErr_SetString(PyExc_IndexError, "string index out of range");
        return -1;
    }
    if (fill_char > PyUnicode_MAX_CHAR_VALUE(unicode)) {
        PyErr_SetString(PyExc_ValueError,
                         "fill character is bigger than "
                         "the string maximum character");
        return -1;
    }

    maxlen = PyUnicode_GET_LENGTH(unicode) - start;
    length = Py_MIN(maxlen, length);
    if (length <= 0)
        return 0;

    _PyUnicode_Fill(PyUnicode_KIND(unicode), PyUnicode_DATA(unicode),
                    fill_char, start, length);
    return length;
}

static PyObject *
pad(PyObject *self,
    Py_ssize_t left,
    Py_ssize_t right,
    Py_UCS4 fill)
{
    if (left < 0)
        left = 0;
    if (right < 0)
        right = 0;

    if (left == 0 && right == 0)
        return unicode_result_unchanged(self);

    _PyUnicodeUTF8View view;
    if (_PyUnicodeUTF8View_Init(&view, self) < 0) {
        return NULL;
    }
    unsigned char encoded[4];
    Py_ssize_t width = _PyUnicode_WriteUTF8Char(encoded, fill) - encoded;
    if (left > (PY_SSIZE_T_MAX - view.size) / width ||
        right > (PY_SSIZE_T_MAX - view.size - left * width) / width) {
        unicode_utf8_views_clear(&view, 1);
        PyErr_SetString(PyExc_OverflowError, "padded string is too long");
        return NULL;
    }
    int surrogates = Py_UNICODE_IS_SURROGATE(fill);
    Py_UCS4 maxchar = unicode_utf8_metadata(self, &surrogates);
    maxchar = Py_MAX(maxchar, fill);
    char *out;
    PyObject *result = unicode_new_utf8(view.size + (left + right) * width,
        PyUnicode_GET_LENGTH(self) + left + right, maxchar, surrogates, &out);
    if (result != NULL) {
        _PyBytes_RepeatBuffer(out, left * width, (const char *)encoded, width);
        memcpy(out + left * width, view.data, view.size);
        _PyBytes_RepeatBuffer(out + left * width + view.size, right * width,
                             (const char *)encoded, width);
    }
    unicode_utf8_views_clear(&view, 1);
    return result != NULL && PyUnicode_GET_LENGTH(result) < 2
        ? unicode_result(result) : result;
}

static int
unicode_utf8_append_slice(PyObject *list, PyObject *self, const char *data,
                          Py_ssize_t size, Py_ssize_t start, Py_ssize_t end)
{
    PyObject *part = unicode_utf8_slice(self, data, size, start, end, -1);
    if (part == NULL) {
        return -1;
    }
    return _PyList_AppendTakeRef((PyListObject *)list, part);
}

/* ASCII whitespace and the first byte of the other whitespace characters
   below U+3000: U+0085, U+00A0, U+1680 and U+2000-U+205F. */
static const unsigned char utf8_space_hint[256] = {
    [0x09] = 1, [0x0a] = 1, [0x0b] = 1, [0x0c] = 1, [0x0d] = 1,
    [0x1c] = 1, [0x1d] = 1, [0x1e] = 1, [0x1f] = 1, [0x20] = 1,
    [0xc2] = 1, [0xe1] = 1, [0xe2] = 1,
};

/* True if the character that starts at p is whitespace.  Its first byte is
   marked in utf8_space_hint or is larger than 0xE2: from U+3000 (0xE3 0x80
   0x80), no other character is whitespace (test_str checks it), and they are
   not decoded. */
static inline int
utf8_is_space(const unsigned char *p)
{
    if (*p >= 0xe3) {
        /* A single test: 0xE3 0x80 starts the frequent CJK punctuation. */
        return ((p[0] ^ 0xe3) | (p[1] ^ 0x80) | (p[2] ^ 0x80)) == 0;
    }
    return *p < 0x80 || _PyUnicode_IsWhitespace(unicode_utf8_next(&p));
}

/* Return the first whitespace character, or `end`. */
static const unsigned char *
utf8_find_space(const unsigned char *p, const unsigned char *end)
{
    while (p < end) {
        unsigned char ch = *p;
        if (ch >= 0xe3) {
            if (utf8_is_space(p)) {
                break;
            }
            /* The next position must not depend on the byte that was read,
               or the loop waits for each byte: the last byte of a character
               of 4 bytes is skipped below. */
            p += 3;
        }
        else if (utf8_space_hint[ch] && utf8_is_space(p)) {
            break;
        }
        else {
            p++;                /* a character, or one of its bytes */
        }
    }
    return p;
}

/* Return the end of the last whitespace character, or `start`. */
static const unsigned char *
utf8_rfind_space(const unsigned char *start, const unsigned char *p)
{
    while (p > start) {
        const unsigned char *first = p - 1;
        while ((*first & 0xc0) == 0x80) {
            first--;
        }
        if ((*first >= 0xe3 || utf8_space_hint[*first])
            && utf8_is_space(first)) {
            break;
        }
        p = first;
    }
    return p;
}

static PyObject *
unicode_split_whitespace_utf8(PyObject *self, const char *data, Py_ssize_t size,
                              Py_ssize_t maxsplit, int reverse)
{
    const unsigned char *start = (const unsigned char *)data;
    const unsigned char *end = start + size;
    const unsigned char *p = reverse ? end : start;
    const unsigned char *limit = reverse ? start : end;
    PyObject *list = PyList_New(0);
    if (list == NULL) {
        return NULL;
    }
    while (p != limit) {
        const unsigned char *next;
        while (p != limit) {
            next = p;
            Py_UCS4 ch = reverse ? unicode_utf8_prev(&next)
                                : unicode_utf8_next(&next);
            if (!Py_UNICODE_ISSPACE(ch)) {
                break;
            }
            p = next;
        }
        if (p == limit) {
            break;
        }
        const unsigned char *word = p;
        if (maxsplit == 0) {
            p = limit;
        }
        else {
            p = reverse ? utf8_rfind_space(start, p) : utf8_find_space(p, end);
            if (maxsplit > 0) {
                maxsplit--;
            }
        }
        if (unicode_utf8_append_slice(list, self, data, size,
                (reverse ? p : word) - start, (reverse ? word : p) - start) < 0) {
            Py_DECREF(list);
            return NULL;
        }
    }
    if (reverse) {
        PyList_Reverse(list);
    }
    return list;
}

/* Find the first byte that can start a line break: an ASCII control
   character, or 0xC2 or 0xE2, which start U+0085, U+2028 and U+2029. */
static const unsigned char *
utf8_find_linebreak(const unsigned char *p, const unsigned char *end)
{
    const uint64_t ones = 0x0101010101010101ULL;
    for (; end - p >= 8; p += 8) {
        uint64_t word;
        memcpy(&word, p, 8);
#if PY_BIG_ENDIAN
        word = _Py_bswap64(word);
#endif
        /* Set the high bit of these bytes.  A match can borrow from the next
           byte, so only the first one is exact. */
        uint64_t lead = (word & (ones * 0xdf)) ^ (ones * 0xc2);
        uint64_t found = (((word - ones * 0x20) & ~word)
                          | ((lead - ones) & ~lead)) & (ones * 0x80);
        if (found) {
            /* The number of bytes before the first one */
            found >>= 7;
            return p + ((((found - 1) & ~found & ones) * ones) >> 56);
        }
    }
    while (p < end && *p >= 0x20 && *p != 0xc2 && *p != 0xe2) {
        p++;
    }
    return p;
}

static PyObject *
unicode_splitlines_utf8(PyObject *self, const char *data, Py_ssize_t size,
                        int keepends)
{
    const unsigned char *start = (const unsigned char *)data;
    const unsigned char *end = start + size;
    const unsigned char *p = start, *line = start;
    PyObject *list = PyList_New(0);
    if (list == NULL) {
        return NULL;
    }
    while (1) {
        /* Skip the characters which cannot be a line break without decoding
           them. */
        p = utf8_find_linebreak(p, end);
        if (p == end) {
            break;
        }
        const unsigned char *before = p;
        unsigned char ch = *p++;
        if (ch < 0x80 && !ascii_linebreak[ch]) {
            continue;           /* another control character */
        }
        if (ch == '\r' && *p == '\n') {
            p++;
        }
        else if (ch == 0xc2 && *p++ != 0x85) {
            continue;           /* not U+0085 */
        }
        else if (ch == 0xe2) {
            p += 2;
            if (p[-2] != 0x80 || (p[-1] & 0xfe) != 0xa8) {
                continue;       /* not U+2028 or U+2029 */
            }
        }
        if (unicode_utf8_append_slice(list, self, data, size, line - start,
                                      (keepends ? p : before) - start) < 0) {
            goto error;
        }
        line = p;
    }
    if (line < end && unicode_utf8_append_slice(list, self, data, size,
                                               line - start, size) < 0) {
        goto error;
    }
    return list;
error:
    Py_DECREF(list);
    return NULL;
}

PyObject *
PyUnicode_Splitlines(PyObject *string, int keepends)
{
    if (ensure_unicode(string) < 0) {
        return NULL;
    }
    if (PyUnicode_IS_ASCII(string)) {
        return asciilib_splitlines(string, PyUnicode_1BYTE_DATA(string),
                                   PyUnicode_GET_LENGTH(string), keepends);
    }
    _PyUnicodeUTF8View view;
    if (_PyUnicodeUTF8View_Init(&view, string) < 0) {
        return NULL;
    }
    PyObject *list = unicode_splitlines_utf8(string, view.data, view.size,
                                            keepends);
    _PyUnicodeUTF8View_Clear(&view);
    return list;
}

static PyObject *
unicode_split_common(PyObject *self, PyObject *substring,
                     Py_ssize_t maxcount, int reverse)
{
    if (substring != NULL && PyUnicode_GET_LENGTH(substring) == 0) {
        PyErr_SetString(PyExc_ValueError, "empty separator");
        return NULL;
    }
    /* Only a separator that is longer or wider than the string returns an
       instance of a subclass itself (the width of an FSR-primary separator
       may be overestimated and is not used). */
    if (substring != NULL && unicode_cannot_contain(self, substring) &&
        (PyUnicode_CheckExact(self) ||
         PyUnicode_GET_LENGTH(self) < PyUnicode_GET_LENGTH(substring) ||
         PyUnicode_KIND(self) < PyUnicode_KIND(substring))) {
        PyObject *list = PyList_New(1);
        if (list != NULL) {
            PyList_SET_ITEM(list, 0, Py_NewRef(self));
        }
        return list;
    }
    if (substring != NULL && maxcount == 0) {
        PyObject *item = unicode_result_unchanged(self);
        if (item == NULL) {
            return NULL;
        }
        PyObject *list = PyList_New(1);
        if (list == NULL) {
            Py_DECREF(item);
            return NULL;
        }
        PyList_SET_ITEM(list, 0, item);
        return list;
    }
    if (substring == NULL && PyUnicode_IS_ASCII(self)) {
        const Py_UCS1 *data = PyUnicode_1BYTE_DATA(self);
        Py_ssize_t length = PyUnicode_GET_LENGTH(self);
        maxcount = maxcount < 0 ? PY_SSIZE_T_MAX : maxcount;
        return reverse
            ? asciilib_rsplit_whitespace(self, data, length, maxcount)
            : asciilib_split_whitespace(self, data, length, maxcount);
    }
    _PyUnicodeUTF8View views[2] = {{0}};
    if (unicode_utf8_view(&views[0], self) < 0) {
        return NULL;
    }
    PyObject *result = NULL;
    if (substring == NULL) {
        result = unicode_split_whitespace_utf8(self, views[0].data,
                                               views[0].size, maxcount, reverse);
    }
    else if (unicode_utf8_view(&views[1], substring) == 0) {
        maxcount = maxcount < 0 ? PY_SSIZE_T_MAX : maxcount;
        result = reverse
            ? utf8lib_rsplit(self, (const Py_UCS1 *)views[0].data, views[0].size,
                             (const Py_UCS1 *)views[1].data, views[1].size, maxcount)
            : utf8lib_split(self, (const Py_UCS1 *)views[0].data, views[0].size,
                            (const Py_UCS1 *)views[1].data, views[1].size, maxcount);
    }
    unicode_utf8_views_clear(views, 2);
    return result;
}

/* Valid UTF-8 (including our surrogatepass sequences) is self-synchronizing:
   a nonempty encoded substring can only match at code point boundaries. */
static PyObject *
unicode_replace_utf8(PyObject *self, PyObject *old, PyObject *new,
                     Py_ssize_t maxcount, const char *src, Py_ssize_t size,
                     const char *old_data, Py_ssize_t old_size,
                     const char *new_data, Py_ssize_t new_size)
{
    Py_ssize_t length = PyUnicode_GET_LENGTH(self);
    if (maxcount < 0) {
        maxcount = PY_SSIZE_T_MAX;
    }
    Py_ssize_t count, first = 0, result_size = size;
    if (old_size == 0) {
        count = Py_MIN(length + 1, maxcount);
    }
    else if (old_size == new_size) {
        /* The size does not change: the matches are counted while copying. */
        first = utf8lib_find((const Py_UCS1 *)src, size,
                             (const Py_UCS1 *)old_data, old_size, 0);
        count = first < 0 ? 0 : maxcount;
    }
    else {
        count = utf8lib_count((const Py_UCS1 *)src, size,
                              (const Py_UCS1 *)old_data, old_size, maxcount);
    }
    if (count == 0 || (old_size == 0 && new_size == 0)) {
        return unicode_result_unchanged(self);
    }
    if (old_size != new_size) {
        Py_ssize_t remaining = size - count * old_size;
        Py_ssize_t limit = PY_SSIZE_T_MAX - sizeof(PyCompactUnicodeObject) - 1;
        if (remaining > limit ||
            (new_size && count > (limit - remaining) / new_size)) {
            PyErr_SetString(PyExc_OverflowError, "replace string is too long");
            return NULL;
        }
        result_size = remaining + count * new_size;
    }
    /* ASCII operands give an ASCII result.  The metadata of any other result
       is recomputed below: removing the last wide character or surrogate can
       narrow the representation or make strict UTF-8 export possible. */
    PyObject *result = NULL;
    PyCompactUnicodeObject *u = NULL;
    char *out;
    if (PyUnicode_IS_ASCII(self) && PyUnicode_IS_ASCII(new)) {
        result = PyUnicode_New(result_size, 127);
        if (result == NULL) {
            return NULL;
        }
        out = (char *)_PyUnicode_GetPrimaryUTF8(result, NULL);
    }
    else {
        u = PyObject_Malloc(sizeof(*u) + result_size + 1);
        if (u == NULL) {
            return PyErr_NoMemory();
        }
        out = (char *)(u + 1);
        out[result_size] = 0;
    }
    if (old_size == 1 && new_size == 1) {
        /* Preserve the cheap ASCII character replacement. */
        memcpy(out, src, size);
        ucs1lib_replace_1char_inplace((Py_UCS1 *)out + first,
                                      (Py_UCS1 *)out + size,
                                      (unsigned char)old_data[0],
                                      (unsigned char)new_data[0], maxcount);
    }
    else {
        Py_ssize_t pos = first, i;
        memcpy(out, src, first);
        out += first;
        for (i = 0; i < count; i++) {
            if (old_size != 0) {
                /* A single byte is searched without a call. */
                const Py_UCS1 *rest = (const Py_UCS1 *)src + pos;
                Py_ssize_t match = old_size == 1
                    ? ucs1lib_find_char(rest, size - pos, (Py_UCS1)old_data[0])
                    : utf8lib_find(rest, size - pos,
                                   (const Py_UCS1 *)old_data, old_size, 0);
                if (match < 0) {
                    assert(old_size == new_size);
                    break;
                }
                memcpy(out, src + pos, match);
                out += match;
                pos += match + old_size;
            }
            memcpy(out, new_data, new_size);
            out += new_size;
            if (old_size == 0 && i + 1 < count) {
                const unsigned char *next = (const unsigned char *)src + pos;
                (void)unicode_utf8_next(&next);
                Py_ssize_t width = next - ((const unsigned char *)src + pos);
                memcpy(out, src + pos, width);
                out += width;
                pos += width;
            }
        }
        memcpy(out, src + pos, size - pos);
        count = i;
    }
    if (result != NULL) {
        return unicode_result(result);
    }

    Py_ssize_t result_length = length
        + count * (PyUnicode_GET_LENGTH(new) - PyUnicode_GET_LENGTH(old));
    int surrogates;
    Py_UCS4 maxchar = unicode_utf8_maxchar((char *)(u + 1), result_size,
                                           &surrogates);
    if (maxchar < 128 || (result_length == 1 && maxchar < 256)) {
        result = _PyUnicode_FromUTF8AndMetadata((char *)(u + 1), result_size,
                                                result_length, maxchar, 0);
        PyObject_Free(u);
        return result;
    }
    _PyObject_Init((PyObject *)u, &PyUnicode_Type);
    u->_base.length = result_length;
    u->_base.hash = -1;
    u->_base.state = (struct _PyUnicodeObject_state) {
        .kind = maxchar < 256 ? 1 : maxchar < 65536 ? 2 : 4,
        .compact = 1, .utf8_storage = 1, .has_surrogates = surrogates,
    };
    u->utf8_length = result_size;
    u->fsr = NULL;
    return (PyObject *)u;
}

static PyObject *
replace(PyObject *self, PyObject *str1,
        PyObject *str2, Py_ssize_t maxcount)
{
    if (maxcount == 0 || str1 == str2 || unicode_cannot_contain(self, str1)) {
        return unicode_result_unchanged(self);
    }
    if (PyUnicode_IS_ASCII(self) && PyUnicode_IS_ASCII(str1)
        && PyUnicode_GET_LENGTH(str1) == 1) {
        const char *data = _PyUnicode_GetPrimaryUTF8(self, NULL);
        char ch = *_PyUnicode_GetPrimaryUTF8(str1, NULL);
        // Avoid creating views (and encoding str2) when nothing can change.
        if (memchr(data, ch, PyUnicode_GET_LENGTH(self)) == NULL) {
            return unicode_result_unchanged(self);
        }
    }
    _PyUnicodeUTF8View views[3] = {{0}};
    PyObject *args[3] = {self, str1, str2};
    PyObject *result = NULL;
    for (int i = 0; i < 3; i++) {
        if (unicode_utf8_view(&views[i], args[i]) < 0) {
            goto done;
        }
    }
    result = unicode_replace_utf8(self, str1, str2, maxcount,
                                  views[0].data, views[0].size,
                                  views[1].data, views[1].size,
                                  views[2].data, views[2].size);
 done:
    unicode_utf8_views_clear(views, 3);
    return result;
}

/* --- Unicode Object Methods --------------------------------------------- */

/*[clinic input]
str.title as unicode_title

Return a version of the string where each word is titlecased.

More specifically, words start with uppercased characters and all
remaining cased characters have lower case.
[clinic start generated code]*/

static PyObject *
unicode_title_impl(PyObject *self)
/*[clinic end generated code: output=c75ae03809574902 input=2a07e2c7df94627a]*/
{
    return case_operation(self, UNICODE_CASE_TITLE);
}

/*[clinic input]
str.capitalize as unicode_capitalize

Return a capitalized version of the string.

More specifically, make the first character have upper case and the
rest lower case.
[clinic start generated code]*/

static PyObject *
unicode_capitalize_impl(PyObject *self)
/*[clinic end generated code: output=e49a4c333cdb7667 input=e50e50ed45a654cf]*/
{
    if (PyUnicode_GET_LENGTH(self) == 0)
        return unicode_result_unchanged(self);
    return case_operation(self, UNICODE_CASE_CAPITALIZE);
}

/*[clinic input]
str.casefold as unicode_casefold

Return a version of the string suitable for caseless comparisons.
[clinic start generated code]*/

static PyObject *
unicode_casefold_impl(PyObject *self)
/*[clinic end generated code: output=0120daf657ca40af input=384d66cc2ae30daf]*/
{
    if (PyUnicode_IS_ASCII(self))
        return ascii_upper_or_lower(self, 1);
    return case_operation(self, UNICODE_CASE_FOLD);
}


/* Argument converter. Accepts a single Unicode character. */

static int
convert_uc(PyObject *obj, void *addr)
{
    Py_UCS4 *fillcharloc = (Py_UCS4 *)addr;

    if (!PyUnicode_Check(obj)) {
        PyErr_Format(PyExc_TypeError,
                     "The fill character must be a unicode character, "
                     "not %.100s", Py_TYPE(obj)->tp_name);
        return 0;
    }
    if (PyUnicode_GET_LENGTH(obj) != 1) {
        PyErr_SetString(PyExc_TypeError,
                        "The fill character must be exactly one character long");
        return 0;
    }
    *fillcharloc = PyUnicode_READ_CHAR(obj, 0);
    return 1;
}

/*[clinic input]
str.center as unicode_center

    width: Py_ssize_t
    fillchar: Py_UCS4 = ' '
    /

Return a centered string of length width.

Padding is done using the specified fill character (default is
a space).
[clinic start generated code]*/

static PyObject *
unicode_center_impl(PyObject *self, Py_ssize_t width, Py_UCS4 fillchar)
/*[clinic end generated code: output=420c8859effc7c0c input=df91017dfd186a78]*/
{
    Py_ssize_t marg, left;

    if (PyUnicode_GET_LENGTH(self) >= width)
        return unicode_result_unchanged(self);

    marg = width - PyUnicode_GET_LENGTH(self);
    left = marg / 2 + (marg & width & 1);

    return pad(self, left, marg - left, fillchar);
}

/* This function assumes that str1 and str2 are readied by the caller. */

static int
unicode_compare(PyObject *str1, PyObject *str2)
{
    Py_ssize_t bytes1, bytes2;
    const char *utf8_1 = _PyUnicode_GetPrimaryUTF8(str1, &bytes1);
    const char *utf8_2 = _PyUnicode_GetPrimaryUTF8(str2, &bytes2);
    if (utf8_1 != NULL && utf8_2 != NULL) {
        int cmp = memcmp(utf8_1, utf8_2, Py_MIN(bytes1, bytes2));
        if (cmp != 0) {
            return cmp < 0 ? -1 : 1;
        }
        return (bytes1 > bytes2) - (bytes1 < bytes2);
    }

    Py_ssize_t length1 = PyUnicode_GET_LENGTH(str1);
    Py_ssize_t length2 = PyUnicode_GET_LENGTH(str2);
    unicode_scan left, right;
    unicode_scan_init(&left, str1);
    unicode_scan_init(&right, str2);
    for (Py_ssize_t i = 0; i < Py_MIN(length1, length2); i++) {
        Py_UCS4 a = unicode_scan_next(&left, i);
        Py_UCS4 b = unicode_scan_next(&right, i);
        if (a != b) {
            return a < b ? -1 : 1;
        }
    }
    return (length1 > length2) - (length1 < length2);
}


int
_PyUnicode_Equal(PyObject *str1, PyObject *str2)
{
    assert(PyUnicode_Check(str1));
    assert(PyUnicode_Check(str2));
    if (str1 == str2) {
        return 1;
    }
    return unicode_eq(str1, str2);
}


int
PyUnicode_Equal(PyObject *str1, PyObject *str2)
{
    if (!PyUnicode_Check(str1)) {
        PyErr_Format(PyExc_TypeError,
                     "first argument must be str, not %T", str1);
        return -1;
    }
    if (!PyUnicode_Check(str2)) {
        PyErr_Format(PyExc_TypeError,
                     "second argument must be str, not %T", str2);
        return -1;
    }

    return _PyUnicode_Equal(str1, str2);
}


int
PyUnicode_Compare(PyObject *left, PyObject *right)
{
    if (PyUnicode_Check(left) && PyUnicode_Check(right)) {
        /* a string is equal to itself */
        if (left == right)
            return 0;

        return unicode_compare(left, right);
    }
    PyErr_Format(PyExc_TypeError,
                 "Can't compare %.100s and %.100s",
                 Py_TYPE(left)->tp_name,
                 Py_TYPE(right)->tp_name);
    return -1;
}

int
PyUnicode_CompareWithASCIIString(PyObject* uni, const char* str)
{
    Py_ssize_t i;
    Py_UCS4 chr;
    unicode_scan reader;

    assert(_PyUnicode_CHECK(uni));
    unicode_scan_init(&reader, uni);
    if (reader.data != NULL && reader.kind == PyUnicode_1BYTE_KIND) {
        const void *data = reader.data;
        size_t len1 = (size_t)PyUnicode_GET_LENGTH(uni);
        size_t len, len2 = strlen(str);
        int cmp;

        len = Py_MIN(len1, len2);
        cmp = memcmp(data, str, len);
        if (cmp != 0) {
            if (cmp < 0)
                return -1;
            else
                return 1;
        }
        if (len1 > len2)
            return 1; /* uni is longer */
        if (len1 < len2)
            return -1; /* str is longer */
        return 0;
    }
    else {
        /* Compare Unicode string and source character set string */
        for (i = 0; (chr = unicode_scan_next(&reader, i)) && str[i]; i++)
            if (chr != (unsigned char)str[i])
                return (chr < (unsigned char)(str[i])) ? -1 : 1;
        /* This check keeps Python strings that end in '\0' from comparing equal
         to C strings identical up to that point. */
        if (PyUnicode_GET_LENGTH(uni) != i || chr)
            return 1; /* uni is longer */
        if (str[i])
            return -1; /* str is longer */
        return 0;
    }
}


int
PyUnicode_EqualToUTF8(PyObject *unicode, const char *str)
{
    return PyUnicode_EqualToUTF8AndSize(unicode, str, strlen(str));
}

int
PyUnicode_EqualToUTF8AndSize(PyObject *unicode, const char *str, Py_ssize_t size)
{
    assert(_PyUnicode_CHECK(unicode));
    assert(str);

    if (_PyASCIIObject_CAST(unicode)->state.utf8_storage &&
        _PyASCIIObject_CAST(unicode)->state.has_surrogates) {
        return 0;
    }
    if (PyUnicode_IS_ASCII(unicode)) {
        Py_ssize_t len = PyUnicode_GET_LENGTH(unicode);
        return size == len &&
            memcmp(PyUnicode_1BYTE_DATA(unicode), str, len) == 0;
    }
    if (PyUnicode_UTF8(unicode) != NULL) {
        Py_ssize_t len = PyUnicode_UTF8_LENGTH(unicode);
        return size == len &&
            memcmp(PyUnicode_UTF8(unicode), str, len) == 0;
    }

    Py_ssize_t len = PyUnicode_GET_LENGTH(unicode);
    if ((size_t)len >= (size_t)size || (size_t)len < (size_t)size / 4) {
        return 0;
    }
    const unsigned char *s = (const unsigned char *)str;
    const unsigned char *ends = s + (size_t)size;
    int kind = PyUnicode_KIND(unicode);
    const void *data = PyUnicode_DATA(unicode);
    /* Compare Unicode string and UTF-8 string */
    for (Py_ssize_t i = 0; i < len; i++) {
        Py_UCS4 ch = PyUnicode_READ(kind, data, i);
        if (ch < 0x80) {
            if (ends == s || s[0] != ch) {
                return 0;
            }
            s += 1;
        }
        else if (ch < 0x800) {
            if ((ends - s) < 2 ||
                s[0] != (0xc0 | (ch >> 6)) ||
                s[1] != (0x80 | (ch & 0x3f)))
            {
                return 0;
            }
            s += 2;
        }
        else if (ch < 0x10000) {
            if (Py_UNICODE_IS_SURROGATE(ch) ||
                (ends - s) < 3 ||
                s[0] != (0xe0 | (ch >> 12)) ||
                s[1] != (0x80 | ((ch >> 6) & 0x3f)) ||
                s[2] != (0x80 | (ch & 0x3f)))
            {
                return 0;
            }
            s += 3;
        }
        else {
            assert(ch <= MAX_UNICODE);
            if ((ends - s) < 4 ||
                s[0] != (0xf0 | (ch >> 18)) ||
                s[1] != (0x80 | ((ch >> 12) & 0x3f)) ||
                s[2] != (0x80 | ((ch >> 6) & 0x3f)) ||
                s[3] != (0x80 | (ch & 0x3f)))
            {
                return 0;
            }
            s += 4;
        }
    }
    return s == ends;
}

int
_PyUnicode_EqualToASCIIString(PyObject *unicode, const char *str)
{
    size_t len;
    assert(_PyUnicode_CHECK(unicode));
    assert(str);
#ifndef NDEBUG
    for (const char *p = str; *p; p++) {
        assert((unsigned char)*p < 128);
    }
#endif
    if (!PyUnicode_IS_ASCII(unicode))
        return 0;
    len = (size_t)PyUnicode_GET_LENGTH(unicode);
    return strlen(str) == len &&
           memcmp(PyUnicode_1BYTE_DATA(unicode), str, len) == 0;
}

PyObject *
PyUnicode_RichCompare(PyObject *left, PyObject *right, int op)
{
    int result;

    if (!PyUnicode_Check(left) || !PyUnicode_Check(right))
        Py_RETURN_NOTIMPLEMENTED;

    if (left == right) {
        switch (op) {
        case Py_EQ:
        case Py_LE:
        case Py_GE:
            /* a string is equal to itself */
            Py_RETURN_TRUE;
        case Py_NE:
        case Py_LT:
        case Py_GT:
            Py_RETURN_FALSE;
        default:
            PyErr_BadArgument();
            return NULL;
        }
    }
    else if (op == Py_EQ || op == Py_NE) {
        result = unicode_eq(left, right);
        result ^= (op == Py_NE);
        return PyBool_FromLong(result);
    }
    else {
        result = unicode_compare(left, right);
        Py_RETURN_RICHCOMPARE(result, 0, op);
    }
}

int
PyUnicode_Contains(PyObject *str, PyObject *substr)
{
    if (!PyUnicode_Check(substr)) {
        PyErr_Format(PyExc_TypeError,
                     "'in <string>' requires string as left operand, not %.100s",
                     Py_TYPE(substr)->tp_name);
        return -1;
    }
    if (ensure_unicode(str) < 0) {
        return -1;
    }
    if (unicode_cannot_contain(str, substr)) {
        return 0;
    }
    if (PyUnicode_GET_LENGTH(substr) == 0) {
        return 1;
    }
    str = unicode_utf8_holder(str);
    if (str == NULL) {
        return -1;
    }
    _PyUnicodeUTF8View views[2];
    if (unicode_utf8_pair_init(views, str, substr) < 0) {
        return -1;
    }
    int result = utf8lib_find((const Py_UCS1 *)views[0].data, views[0].size,
                              (const Py_UCS1 *)views[1].data, views[1].size, 0) >= 0;
    unicode_utf8_views_clear(views, 2);
    return result;
}

/* Concatenate without materializing either operand's FSR. */
static PyObject *
unicode_concat_utf8(PyObject *left, PyObject *right)
{
    Py_ssize_t size1 = 0, size2 = 0;
    const char *data1 = _PyUnicode_GetPrimaryUTF8(left, &size1);
    const char *data2 = _PyUnicode_GetPrimaryUTF8(right, &size2);
    if (data1 == NULL || data2 == NULL) {
        // FSR-primary operand: unicode_join() computes the result metadata.
        PyObject *parts[2] = {left, right};
        return _PyUnicode_JoinArray(&_Py_STR(empty), parts, 2);
    }
    if (size2 > PY_SSIZE_T_MAX - size1) {
        return PyErr_NoMemory();
    }
    PyCompactUnicodeObject *u = unicode_alloc_utf8(
        size1 + size2,
        PyUnicode_GET_LENGTH(left) + PyUnicode_GET_LENGTH(right),
        Py_MAX(PyUnicode_KIND(left), PyUnicode_KIND(right)),
        _PyASCIIObject_CAST(left)->state.has_surrogates |
        _PyASCIIObject_CAST(right)->state.has_surrogates);
    if (u == NULL) {
        return NULL;
    }
    memcpy(u + 1, data1, size1);
    memcpy((char *)(u + 1) + size1, data2, size2);
    return (PyObject *)u;
}

/* Concat to string or Unicode object giving a new Unicode object. */

PyObject *
PyUnicode_Concat(PyObject *left, PyObject *right)
{
    PyObject *result;
    Py_ssize_t left_len, right_len, new_len;

    if (ensure_unicode(left) < 0)
        return NULL;

    if (!PyUnicode_Check(right)) {
        PyErr_Format(PyExc_TypeError,
            "can only concatenate str (not \"%.200s\") to str",
            Py_TYPE(right)->tp_name);
        return NULL;
    }

    /* Shortcuts */
    PyObject *empty = _PyUnicode_GetEmpty();  // Borrowed reference
    if (left == empty) {
        return PyUnicode_FromObject(right);
    }
    if (right == empty) {
        return PyUnicode_FromObject(left);
    }

    left_len = PyUnicode_GET_LENGTH(left);
    right_len = PyUnicode_GET_LENGTH(right);
    if (left_len > PY_SSIZE_T_MAX - right_len) {
        PyErr_SetString(PyExc_OverflowError,
                        "strings are too large to concat");
        return NULL;
    }
    if (!PyUnicode_IS_ASCII(left) || !PyUnicode_IS_ASCII(right)) {
        return unicode_concat_utf8(left, right);
    }
    new_len = left_len + right_len;

    /* Concat the two Unicode strings */
    result = PyUnicode_New(new_len, 127);
    if (result == NULL)
        return NULL;
    char *data = (char *)_PyUnicode_GetPrimaryUTF8(result, NULL);
    memcpy(data, _PyUnicode_GetPrimaryUTF8(left, NULL), left_len);
    memcpy(data + left_len, _PyUnicode_GetPrimaryUTF8(right, NULL), right_len);
    assert(_PyUnicode_CheckConsistency(result, 1));
    return result;
}

/* Only a uniquely owned compact UTF-8 object can be resized this way.
   The legacy write APIs deliberately continue to reject UTF-8 primary
   storage, whose FSR is a read-only cache. */
static int
unicode_append_utf8_inplace(PyObject **p_left, PyObject *right)
{
    PyObject *left = *p_left;
    PyCompactUnicodeObject *u = _PyCompactUnicodeObject_CAST(left);
    Py_ssize_t right_size = 0;
    const char *right_data = _PyUnicode_GetPrimaryUTF8(right, &right_size);
    assert(left != right);
    _PyUnicodeUTF8View view = {0};
    unsigned int right_kind = PyUnicode_KIND(right);
    int surrogates = _PyASCIIObject_CAST(right)->state.has_surrogates;
    if (right_data == NULL) {
        if (_PyUnicodeUTF8View_Init(&view, right) < 0) {
            return -1;
        }
        right_data = view.data;
        right_size = view.size;
        surrogates = 0;
        Py_UCS4 maxchar = unicode_utf8_metadata(right, &surrogates);
        right_kind = maxchar < 256 ? 1 : maxchar < 65536 ? 2 : 4;
    }
    Py_ssize_t old_size = u->utf8_length;
    if (right_size > PY_SSIZE_T_MAX - (Py_ssize_t)sizeof(*u) - 1 - old_size) {
        _PyUnicodeUTF8View_Clear(&view);
        PyErr_NoMemory();
        return -1;
    }
    Py_ssize_t size = old_size + right_size;
#ifdef Py_TRACE_REFS
    _Py_ForgetReference(left);
#endif
    _PyReftracerTrack(left, PyRefTracer_DESTROY);
    PyObject *res = PyObject_Realloc(left, sizeof(*u) + size + 1);
    if (res == NULL) {
        _Py_NewReferenceNoTotal(left);
        _PyUnicodeUTF8View_Clear(&view);
        PyErr_NoMemory();
        return -1;
    }
    _Py_NewReferenceNoTotal(res);
    *p_left = res;
    u = _PyCompactUnicodeObject_CAST(res);
    /* Any previously decoded FSR describes the old contents. There can be
       no live export holding an owning reference when left is unique. */
    unicode_clear_caches(res);
    u->_base.length += PyUnicode_GET_LENGTH(right);
    u->_base.state.kind = Py_MAX(PyUnicode_KIND(res), right_kind);
    u->_base.state.has_surrogates |= surrogates;
    u->utf8_length = size;
    memcpy((char *)(u + 1) + old_size, right_data, right_size);
    ((char *)(u + 1))[size] = 0;
    _PyUnicodeUTF8View_Clear(&view);
    assert(_PyUnicode_CheckConsistency(res, 1));
    return 0;
}

void
PyUnicode_Append(PyObject **p_left, PyObject *right)
{
    PyObject *left, *res;
    Py_ssize_t left_len, right_len, new_len;

    if (p_left == NULL) {
        if (!PyErr_Occurred())
            PyErr_BadInternalCall();
        return;
    }
    left = *p_left;
    if (right == NULL || left == NULL
        || !PyUnicode_Check(left) || !PyUnicode_Check(right)) {
        if (!PyErr_Occurred())
            PyErr_BadInternalCall();
        goto error;
    }

    /* Shortcuts */
    PyObject *empty = _PyUnicode_GetEmpty();  // Borrowed reference
    if (left == empty) {
        Py_DECREF(left);
        *p_left = Py_NewRef(right);
        return;
    }
    if (right == empty) {
        return;
    }

    left_len = PyUnicode_GET_LENGTH(left);
    right_len = PyUnicode_GET_LENGTH(right);
    if (left_len > PY_SSIZE_T_MAX - right_len) {
        PyErr_SetString(PyExc_OverflowError,
                        "strings are too large to concat");
        goto error;
    }
    if (!PyUnicode_IS_ASCII(left) || !PyUnicode_IS_ASCII(right)) {
        if (left != right && PyUnicode_CheckExact(left) &&
            PyUnicode_CheckExact(right) && PyUnicode_IS_COMPACT(left) &&
            _PyASCIIObject_CAST(left)->state.utf8_storage &&
            _PyObject_IsUniquelyReferenced(left) &&
            PyUnicode_HASH(left) == -1 && !PyUnicode_CHECK_INTERNED(left)) {
            if (unicode_append_utf8_inplace(p_left, right) < 0) {
                goto error;
            }
            return;
        }
        res = unicode_concat_utf8(left, right);
        if (res == NULL) {
            goto error;
        }
        Py_SETREF(*p_left, res);
        return;
    }
    new_len = left_len + right_len;

    if (_PyUnicode_IsModifiable(left) && PyUnicode_CheckExact(right))
    {
        /* append inplace */
        if (unicode_resize(p_left, new_len) != 0)
            goto error;

        /* copy 'right' into the newly allocated area of 'left' */
        char *data = (char *)_PyUnicode_GetPrimaryUTF8(*p_left, NULL);
        memcpy(data + left_len, _PyUnicode_GetPrimaryUTF8(right, NULL), right_len);
    }
    else {
        /* Concat the two Unicode strings */
        res = PyUnicode_New(new_len, 127);
        if (res == NULL)
            goto error;
        char *data = (char *)_PyUnicode_GetPrimaryUTF8(res, NULL);
        memcpy(data, _PyUnicode_GetPrimaryUTF8(left, NULL), left_len);
        memcpy(data + left_len, _PyUnicode_GetPrimaryUTF8(right, NULL), right_len);
        Py_DECREF(left);
        *p_left = res;
    }
    assert(_PyUnicode_CheckConsistency(*p_left, 1));
    return;

error:
    Py_CLEAR(*p_left);
}

void
PyUnicode_AppendAndDel(PyObject **pleft, PyObject *right)
{
    PyUnicode_Append(pleft, right);
    Py_XDECREF(right);
}

/*[clinic input]
@permit_long_summary
@text_signature "($self, sub[, start[, end]], /)"
str.count as unicode_count -> Py_ssize_t

    self as str: self
    sub as substr: unicode
    start: slice_index(accept={int, NoneType}, c_default='0') = None
    end: slice_index(accept={int, NoneType}, c_default='PY_SSIZE_T_MAX') = None
    /

Return the number of non-overlapping occurrences of substring sub in string S[start:end].

Optional arguments start and end are interpreted as in slice
notation.
[clinic start generated code]*/

static Py_ssize_t
unicode_count_impl(PyObject *str, PyObject *substr, Py_ssize_t start,
                   Py_ssize_t end)
/*[clinic end generated code: output=8fcc3aef0b18edbf input=c9209e05438cc352]*/
{
    assert(PyUnicode_Check(str));
    assert(PyUnicode_Check(substr));

    Py_ssize_t length = PyUnicode_GET_LENGTH(str);
    ADJUST_INDICES(start, end, length);
    if (unicode_cannot_contain(str, substr) ||
        end - start < PyUnicode_GET_LENGTH(substr)) {
        return 0;
    }
    if (PyUnicode_GET_LENGTH(substr) == 0) {
        return end - start + 1;
    }
    str = unicode_utf8_holder(str);
    if (str == NULL) {
        return -1;
    }
    _PyUnicodeUTF8View views[2];
    if (unicode_utf8_pair_init(views, str, substr) < 0) {
        return -1;
    }
    const unsigned char *begin = unicode_utf8_at(
        str, views[0].data, views[0].size, length, start);
    const unsigned char *stop = unicode_utf8_at(
        str, views[0].data, views[0].size, length, end);
    Py_ssize_t result = utf8lib_count(begin, stop - begin,
                                     (const Py_UCS1 *)views[1].data,
                                     views[1].size, PY_SSIZE_T_MAX);
    unicode_utf8_views_clear(views, 2);
    return result;
}

/*[clinic input]
str.encode as unicode_encode

    encoding: str(c_default="NULL") = 'utf-8'
        The encoding in which to encode the string.
    errors: str(c_default="NULL") = 'strict'
        The error handling scheme to use for encoding errors.
        The default is 'strict' meaning that encoding errors raise a
        UnicodeEncodeError.  Other possible values are 'ignore', 'replace'
        and 'xmlcharrefreplace' as well as any other name registered with
        codecs.register_error that can handle UnicodeEncodeErrors.

Encode the string using the codec registered for encoding.
[clinic start generated code]*/

static PyObject *
unicode_encode_impl(PyObject *self, const char *encoding, const char *errors)
/*[clinic end generated code: output=bf78b6e2a9470e3c input=b85a9645cb33b729]*/
{
    return PyUnicode_AsEncodedString(self, encoding, errors);
}


static PyObject *
unicode_expandtabs_utf8(PyObject *self, const char *data, Py_ssize_t size,
                        int tabsize)
{
    if (memchr(data, '\t', size) == NULL) {
        return unicode_result_unchanged(self);
    }

    const unsigned char *start = (const unsigned char *)data;
    const unsigned char *end = start + size, *p = start;
    Py_ssize_t bytes = 0, length = 0, column = 0;
    Py_UCS4 maxchar = 0;
    int surrogates = 0;
    while (p < end) {
        const unsigned char *before = p;
        Py_UCS4 ch = unicode_utf8_next(&p);
        maxchar = Py_MAX(maxchar, ch);
        surrogates |= Py_UNICODE_IS_SURROGATE(ch);
        Py_ssize_t width = p - before;
        Py_ssize_t chars = 1;
        if (ch == '\t') {
            chars = width = tabsize > 0 ? tabsize - column % tabsize : 0;
        }
        if (bytes > PY_SSIZE_T_MAX - width) {
            PyErr_SetString(PyExc_OverflowError, "new string is too long");
            return NULL;
        }
        bytes += width;
        length += chars;  /* length and column never exceed bytes. */
        column += chars;
        if (ch == '\r' || ch == '\n') {
            column = 0;
        }
    }
    char *buffer;
    PyObject *result = unicode_new_utf8(bytes, length, maxchar, surrogates,
                                        &buffer);
    if (result == NULL) {
        return NULL;
    }
    char *out = buffer;
    p = start;
    column = 0;
    while (p < end) {
        const unsigned char *before = p;
        Py_UCS4 ch = unicode_utf8_next(&p);
        if (ch == '\t') {
            Py_ssize_t spaces = tabsize > 0 ? tabsize - column % tabsize : 0;
            memset(out, ' ', spaces);
            out += spaces;
            column += spaces;
        }
        else {
            memcpy(out, before, p - before);
            out += p - before;
            column++;
            if (ch == '\r' || ch == '\n') {
                column = 0;
            }
        }
    }
    assert(out == buffer + bytes);
    return length < 2 ? unicode_result(result) : result;
}

/*[clinic input]
str.expandtabs as unicode_expandtabs

    tabsize: int = 8

Return a copy where all tab characters are expanded using spaces.

If tabsize is not given, a tab size of 8 characters is assumed.
[clinic start generated code]*/

static PyObject *
unicode_expandtabs_impl(PyObject *self, int tabsize)
/*[clinic end generated code: output=3457c5dcee26928f input=8a01914034af4c85]*/
{
    unicode_scan reader;
    unicode_scan_init(&reader, self);
    if (reader.data != NULL &&
        findchar(reader.data, reader.kind, PyUnicode_GET_LENGTH(self), '\t', 1) < 0) {
        return unicode_result_unchanged(self);
    }
    _PyUnicodeUTF8View view;
    if (_PyUnicodeUTF8View_Init(&view, self) < 0) {
        return NULL;
    }
    PyObject *result = unicode_expandtabs_utf8(self, view.data, view.size, tabsize);
    unicode_utf8_views_clear(&view, 1);
    return result;
}

/*[clinic input]
@permit_long_summary
str.find as unicode_find = str.count

Return the lowest index in S where substring sub is found, such that sub is contained within S[start:end].

Optional arguments start and end are interpreted as in slice
notation.  Return -1 on failure.
[clinic start generated code]*/

static Py_ssize_t
unicode_find_impl(PyObject *str, PyObject *substr, Py_ssize_t start,
                  Py_ssize_t end)
/*[clinic end generated code: output=51dbe6255712e278 input=f57e93c59d1ee927]*/
{
    Py_ssize_t result = any_find_slice(str, substr, start, end, 1);
    if (result < 0) {
        return -1;
    }
    return result;
}

static PyObject *
unicode_getitem(PyObject *self, Py_ssize_t index)
{
    const void *data;
    int kind;
    Py_UCS4 ch;

    if (!PyUnicode_Check(self)) {
        PyErr_BadArgument();
        return NULL;
    }
    if (index < 0 || index >= PyUnicode_GET_LENGTH(self)) {
        PyErr_SetString(PyExc_IndexError, "string index out of range");
        return NULL;
    }
    if (_PyASCIIObject_CAST(self)->state.utf8_storage) {
        const unsigned char *p = (const unsigned char *)unicode_utf8_data(self)
            + unicode_utf8_offset(self, index);
        return unicode_char(unicode_utf8_next(&p));
    }
    kind = PyUnicode_KIND(self);
    data = PyUnicode_DATA(self);
    ch = PyUnicode_READ(kind, data, index);
    return unicode_char(ch);
}

/* Believe it or not, this produces the same value for ASCII strings
   as bytes_hash(). */
static Py_hash_t
unicode_hash(PyObject *self)
{
    Py_uhash_t x;  /* Unsigned for defined overflow behavior. */

#ifdef Py_DEBUG
    assert(_Py_HashSecret_Initialized);
#endif
    Py_hash_t hash = PyUnicode_HASH(self);
    if (hash != -1) {
        return hash;
    }
    Py_ssize_t size;
    const char *data = _PyUnicode_AsSurrogatepassUTF8(self, &size);
    if (data == NULL) {
        return -1;
    }
    x = Py_HashBuffer(data, size);

    PyUnicode_SET_HASH(self, x);
    return x;
}

/*[clinic input]
@permit_long_summary
str.index as unicode_index = str.count

Return the lowest index in S where substring sub is found, such that sub is contained within S[start:end].

Optional arguments start and end are interpreted as in slice
notation.  Raises ValueError when the substring is not found.
[clinic start generated code]*/

static Py_ssize_t
unicode_index_impl(PyObject *str, PyObject *substr, Py_ssize_t start,
                   Py_ssize_t end)
/*[clinic end generated code: output=77558288837cdf40 input=5900ab84de55e628]*/
{
    Py_ssize_t result = any_find_slice(str, substr, start, end, 1);
    if (result == -1) {
        PyErr_SetString(PyExc_ValueError, "substring not found");
    }
    else if (result < 0) {
        return -1;
    }
    return result;
}

/*[clinic input]
@permit_long_summary
str.isascii as unicode_isascii

Return True if all characters in the string are ASCII, False otherwise.

ASCII characters have code points in the range U+0000-U+007F.
Empty string is ASCII too.
[clinic start generated code]*/

static PyObject *
unicode_isascii_impl(PyObject *self)
/*[clinic end generated code: output=c5910d64b5a8003f input=dc74e1ced821159f]*/
{
    return PyBool_FromLong(PyUnicode_IS_ASCII(self));
}

/*[clinic input]
str.islower as unicode_islower

Return True if the string is a lowercase string, False otherwise.

A string is lowercase if all cased characters in the string are
lowercase and there is at least one cased character in the string.
[clinic start generated code]*/

static PyObject *
unicode_islower_impl(PyObject *self)
/*[clinic end generated code: output=dbd41995bd005b81 input=1879b48dfc628366]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;
    int cased;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1)
        return PyBool_FromLong(
            Py_UNICODE_ISLOWER(unicode_scan_next(&reader, 0)));

    /* Special case for empty strings */
    if (length == 0)
        Py_RETURN_FALSE;

    cased = 0;
    for (i = 0; i < length; i++) {
        const Py_UCS4 ch = unicode_scan_next(&reader, i);

        if (Py_UNICODE_ISUPPER(ch) || Py_UNICODE_ISTITLE(ch))
            Py_RETURN_FALSE;
        else if (!cased && Py_UNICODE_ISLOWER(ch))
            cased = 1;
    }
    return PyBool_FromLong(cased);
}

/*[clinic input]
str.isupper as unicode_isupper

Return True if the string is an uppercase string, False otherwise.

A string is uppercase if all cased characters in the string are
uppercase and there is at least one cased character in the string.
[clinic start generated code]*/

static PyObject *
unicode_isupper_impl(PyObject *self)
/*[clinic end generated code: output=049209c8e7f15f59 input=77d29904aef0e3a0]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;
    int cased;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1)
        return PyBool_FromLong(
            Py_UNICODE_ISUPPER(unicode_scan_next(&reader, 0)) != 0);

    /* Special case for empty strings */
    if (length == 0)
        Py_RETURN_FALSE;

    cased = 0;
    for (i = 0; i < length; i++) {
        const Py_UCS4 ch = unicode_scan_next(&reader, i);

        if (Py_UNICODE_ISLOWER(ch) || Py_UNICODE_ISTITLE(ch))
            Py_RETURN_FALSE;
        else if (!cased && Py_UNICODE_ISUPPER(ch))
            cased = 1;
    }
    return PyBool_FromLong(cased);
}

/*[clinic input]
str.istitle as unicode_istitle

Return True if the string is a title-cased string, False otherwise.

In a title-cased string, upper- and title-case characters may only
follow uncased characters and lowercase characters only cased ones.
[clinic start generated code]*/

static PyObject *
unicode_istitle_impl(PyObject *self)
/*[clinic end generated code: output=e9bf6eb91f5d3f0e input=98d32bd2e1f06f8c]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;
    int cased, previous_is_cased;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1) {
        Py_UCS4 ch = unicode_scan_next(&reader, 0);
        return PyBool_FromLong((Py_UNICODE_ISTITLE(ch) != 0) ||
                               (Py_UNICODE_ISUPPER(ch) != 0));
    }

    /* Special case for empty strings */
    if (length == 0)
        Py_RETURN_FALSE;

    cased = 0;
    previous_is_cased = 0;
    for (i = 0; i < length; i++) {
        const Py_UCS4 ch = unicode_scan_next(&reader, i);

        if (Py_UNICODE_ISUPPER(ch) || Py_UNICODE_ISTITLE(ch)) {
            if (previous_is_cased)
                Py_RETURN_FALSE;
            previous_is_cased = 1;
            cased = 1;
        }
        else if (Py_UNICODE_ISLOWER(ch)) {
            if (!previous_is_cased)
                Py_RETURN_FALSE;
            previous_is_cased = 1;
            cased = 1;
        }
        else
            previous_is_cased = 0;
    }
    return PyBool_FromLong(cased);
}

/*[clinic input]
str.isspace as unicode_isspace

Return True if the string is a whitespace string, False otherwise.

A string is whitespace if all characters in the string are
whitespace and there is at least one character in the string.
[clinic start generated code]*/

static PyObject *
unicode_isspace_impl(PyObject *self)
/*[clinic end generated code: output=163a63bfa08ac2b9 input=29e09560fc23fbeb]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1)
        return PyBool_FromLong(
            Py_UNICODE_ISSPACE(unicode_scan_next(&reader, 0)));

    /* Special case for empty strings */
    if (length == 0)
        Py_RETURN_FALSE;

    for (i = 0; i < length; i++) {
        const Py_UCS4 ch = unicode_scan_next(&reader, i);
        if (!Py_UNICODE_ISSPACE(ch))
            Py_RETURN_FALSE;
    }
    Py_RETURN_TRUE;
}

/*[clinic input]
str.isalpha as unicode_isalpha

Return True if the string is an alphabetic string, False otherwise.

A string is alphabetic if all characters in the string are
alphabetic and there is at least one character in the string.
[clinic start generated code]*/

static PyObject *
unicode_isalpha_impl(PyObject *self)
/*[clinic end generated code: output=cc81b9ac3883ec4f input=9906a07f3e04892e]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1)
        return PyBool_FromLong(
            Py_UNICODE_ISALPHA(unicode_scan_next(&reader, 0)));

    /* Special case for empty strings */
    if (length == 0)
        Py_RETURN_FALSE;

    for (i = 0; i < length; i++) {
        if (!Py_UNICODE_ISALPHA(unicode_scan_next(&reader, i)))
            Py_RETURN_FALSE;
    }
    Py_RETURN_TRUE;
}

/*[clinic input]
@permit_long_summary
str.isalnum as unicode_isalnum

Return True if the string is an alpha-numeric string, False otherwise.

A string is alpha-numeric if all characters in the string are
alpha-numeric and there is at least one character in the string.
[clinic start generated code]*/

static PyObject *
unicode_isalnum_impl(PyObject *self)
/*[clinic end generated code: output=a5a23490ffc3660c input=892f64ebc171fd4f]*/
{
    unicode_scan reader;
    Py_ssize_t len, i;

    unicode_scan_init_inline(&reader, self);
    len = PyUnicode_GET_LENGTH(self);

    /* Shortcut for single character strings */
    if (len == 1) {
        const Py_UCS4 ch = unicode_scan_next(&reader, 0);
        return PyBool_FromLong(Py_UNICODE_ISALNUM(ch));
    }

    /* Special case for empty strings */
    if (len == 0)
        Py_RETURN_FALSE;

    for (i = 0; i < len; i++) {
        const Py_UCS4 ch = unicode_scan_next(&reader, i);
        if (!Py_UNICODE_ISALNUM(ch))
            Py_RETURN_FALSE;
    }
    Py_RETURN_TRUE;
}

/*[clinic input]
str.isdecimal as unicode_isdecimal

Return True if the string is a decimal string, False otherwise.

A string is a decimal string if all characters in the string are
decimal and there is at least one character in the string.
[clinic start generated code]*/

static PyObject *
unicode_isdecimal_impl(PyObject *self)
/*[clinic end generated code: output=fb2dcdb62d3fc548 input=63b0453c48cad0af]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1)
        return PyBool_FromLong(
            Py_UNICODE_ISDECIMAL(unicode_scan_next(&reader, 0)));

    /* Special case for empty strings */
    if (length == 0)
        Py_RETURN_FALSE;

    for (i = 0; i < length; i++) {
        if (!Py_UNICODE_ISDECIMAL(unicode_scan_next(&reader, i)))
            Py_RETURN_FALSE;
    }
    Py_RETURN_TRUE;
}

/*[clinic input]
str.isdigit as unicode_isdigit

Return True if the string is a digit string, False otherwise.

A string is a digit string if all characters in the string are
digits and there is at least one character in the string.
[clinic start generated code]*/

static PyObject *
unicode_isdigit_impl(PyObject *self)
/*[clinic end generated code: output=10a6985311da6858 input=353b03747b062e4b]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1) {
        const Py_UCS4 ch = unicode_scan_next(&reader, 0);
        return PyBool_FromLong(Py_UNICODE_ISDIGIT(ch));
    }

    /* Special case for empty strings */
    if (length == 0)
        Py_RETURN_FALSE;

    for (i = 0; i < length; i++) {
        if (!Py_UNICODE_ISDIGIT(unicode_scan_next(&reader, i)))
            Py_RETURN_FALSE;
    }
    Py_RETURN_TRUE;
}

/*[clinic input]
str.isnumeric as unicode_isnumeric

Return True if the string is a numeric string, False otherwise.

A string is numeric if all characters in the string are numeric and
there is at least one character in the string.
[clinic start generated code]*/

static PyObject *
unicode_isnumeric_impl(PyObject *self)
/*[clinic end generated code: output=9172a32d9013051a input=83b2a072ed7aff48]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1)
        return PyBool_FromLong(
            Py_UNICODE_ISNUMERIC(unicode_scan_next(&reader, 0)));

    /* Special case for empty strings */
    if (length == 0)
        Py_RETURN_FALSE;

    for (i = 0; i < length; i++) {
        if (!Py_UNICODE_ISNUMERIC(unicode_scan_next(&reader, i)))
            Py_RETURN_FALSE;
    }
    Py_RETURN_TRUE;
}

Py_ssize_t
_PyUnicode_ScanIdentifier(PyObject *self)
{
    Py_ssize_t i;
    Py_ssize_t len = PyUnicode_GET_LENGTH(self);
    if (len == 0) {
        /* an empty string is not a valid identifier */
        return 0;
    }

    unicode_scan reader;
    unicode_scan_init_inline(&reader, self);
    Py_UCS4 ch = unicode_scan_next(&reader, 0);
    /* PEP 3131 says that the first character must be in
       XID_Start and subsequent characters in XID_Continue,
       and for the ASCII range, the 2.x rules apply (i.e
       start with letters and underscore, continue with
       letters, digits, underscore). However, given the current
       definition of XID_Start and XID_Continue, it is sufficient
       to check just for these, except that _ must be allowed
       as starting an identifier.  */
    if (!_PyUnicode_IsXidStart(ch) && ch != 0x5F /* LOW LINE */) {
        return 0;
    }

    for (i = 1; i < len; i++) {
        ch = unicode_scan_next(&reader, i);
        if (!_PyUnicode_IsXidContinue(ch)) {
            return i;
        }
    }
    return i;
}

int
PyUnicode_IsIdentifier(PyObject *self)
{
    Py_ssize_t i = _PyUnicode_ScanIdentifier(self);
    Py_ssize_t len = PyUnicode_GET_LENGTH(self);
    /* an empty string is not a valid identifier */
    return len && i == len;
}

/*[clinic input]
@permit_long_summary
str.isidentifier as unicode_isidentifier

Return True if the string is a valid Python identifier, False otherwise.

Call keyword.iskeyword(s) to test whether string s is a reserved
identifier, such as "def" or "class".
[clinic start generated code]*/

static PyObject *
unicode_isidentifier_impl(PyObject *self)
/*[clinic end generated code: output=fe585a9666572905 input=cabde62c20a3be6b]*/
{
    return PyBool_FromLong(PyUnicode_IsIdentifier(self));
}

/*[clinic input]
@permit_long_summary
str.isprintable as unicode_isprintable

Return True if all characters in the string are printable, False otherwise.

A character is printable if repr() may use it in its output.
[clinic start generated code]*/

static PyObject *
unicode_isprintable_impl(PyObject *self)
/*[clinic end generated code: output=3ab9626cd32dd1a0 input=18345ba847084ec5]*/
{
    Py_ssize_t i, length;
    unicode_scan reader;

    length = PyUnicode_GET_LENGTH(self);
    unicode_scan_init_inline(&reader, self);

    /* Shortcut for single character strings */
    if (length == 1)
        return PyBool_FromLong(
            Py_UNICODE_ISPRINTABLE(unicode_scan_next(&reader, 0)));

    for (i = 0; i < length; i++) {
        if (!Py_UNICODE_ISPRINTABLE(unicode_scan_next(&reader, i))) {
            Py_RETURN_FALSE;
        }
    }
    Py_RETURN_TRUE;
}

/*[clinic input]
str.join as unicode_join

    iterable: object
    /

Concatenate any number of strings.

The string whose method is called is inserted in between each given
string.  The result is returned as a new string.

Example: '.'.join(['ab', 'pq', 'rs']) -> 'ab.pq.rs'
[clinic start generated code]*/

static PyObject *
unicode_join(PyObject *self, PyObject *iterable)
/*[clinic end generated code: output=6857e7cecfe7bf98 input=fd330a11ee845fb2]*/
{
    return PyUnicode_Join(self, iterable);
}

static Py_ssize_t
unicode_length(PyObject *self)
{
    return PyUnicode_GET_LENGTH(self);
}

/*[clinic input]
str.ljust as unicode_ljust

    width: Py_ssize_t
    fillchar: Py_UCS4 = ' '
    /

Return a left-justified string of length width.

Padding is done using the specified fill character (default is
a space).
[clinic start generated code]*/

static PyObject *
unicode_ljust_impl(PyObject *self, Py_ssize_t width, Py_UCS4 fillchar)
/*[clinic end generated code: output=1cce0e0e0a0b84b3 input=8a55f06694c20ed6]*/
{
    if (PyUnicode_GET_LENGTH(self) >= width)
        return unicode_result_unchanged(self);

    return pad(self, 0, width - PyUnicode_GET_LENGTH(self), fillchar);
}

/*[clinic input]
str.lower as unicode_lower

Return a copy of the string converted to lowercase.
[clinic start generated code]*/

static PyObject *
unicode_lower_impl(PyObject *self)
/*[clinic end generated code: output=84ef9ed42efad663 input=60a2984b8beff23a]*/
{
    if (PyUnicode_IS_ASCII(self))
        return ascii_upper_or_lower(self, 1);
    return case_operation(self, UNICODE_CASE_LOWER);
}

#define LEFTSTRIP 0
#define RIGHTSTRIP 1
#define BOTHSTRIP 2

/* Arrays indexed by above */
static const char *stripfuncnames[] = {"lstrip", "rstrip", "strip"};

#define STRIPNAME(i) (stripfuncnames[i])

typedef struct {
    const void *data;
    Py_ssize_t length;
    int kind;  /* zero for UTF-8 bytes */
    BLOOM_MASK bloom;
} unicode_stripset;

static int
unicode_stripset_find(Py_UCS4 ch, const unicode_stripset *sep)
{
    if (sep->kind != 0) {
        return findchar(sep->data, sep->kind, sep->length, ch, 1) >= 0;
    }
    unsigned char bytes[4];
    Py_ssize_t size = _PyUnicode_WriteUTF8Char(bytes, ch) - bytes;
    return ucs1lib_find(sep->data, sep->length, bytes, size, 0) >= 0;
}

/* Prepare the separator once, and reject non-members before searching it.
   The tests of whitespace and of the Bloom filter are inlined in the loops. */
static inline Py_ALWAYS_INLINE int
unicode_strip_member(Py_UCS4 ch, const unicode_stripset *sep)
{
    if (sep == NULL) {
        return Py_UNICODE_ISSPACE(ch);
    }
    return BLOOM(sep->bloom, ch) && unicode_stripset_find(ch, sep);
}

static PyObject *
unicode_strip_common(PyObject *self, int striptype, PyObject *sepobj)
{
    Py_ssize_t length = PyUnicode_GET_LENGTH(self);
    if (sepobj == NULL && PyUnicode_IS_ASCII(self)) {
        const Py_UCS1 *data = PyUnicode_1BYTE_DATA(self);
        Py_ssize_t left = 0, right = length;
        if (striptype != RIGHTSTRIP) {
            while (left < right && _Py_ascii_whitespace[data[left]]) {
                left++;
            }
        }
        if (striptype != LEFTSTRIP) {
            while (right > left && _Py_ascii_whitespace[data[right - 1]]) {
                right--;
            }
        }
        return PyUnicode_Substring(self, left, right);
    }
    unicode_stripset stripset, *sep = NULL;
    Py_UCS4 small_sep[8];
    if (sepobj != NULL) {
        unicode_scan scan;
        unicode_scan_init(&scan, sepobj);
        Py_ssize_t seplen = PyUnicode_GET_LENGTH(sepobj);
        stripset.bloom = 0;
        for (Py_ssize_t i = 0; i < seplen; i++) {
            Py_UCS4 ch = unicode_scan_next(&scan, i);
            stripset.bloom |= (1UL << (ch & (BLOOM_WIDTH - 1)));
            if (seplen <= (Py_ssize_t)Py_ARRAY_LENGTH(small_sep)) {
                small_sep[i] = ch;
            }
        }
        if (seplen <= (Py_ssize_t)Py_ARRAY_LENGTH(small_sep)) {
            stripset.data = small_sep;
            stripset.kind = PyUnicode_4BYTE_KIND;
            stripset.length = seplen;
        }
        else if (scan.data != NULL) {
            stripset.data = scan.data;
            stripset.kind = scan.kind;
            stripset.length = seplen;
        }
        else {
            stripset.data = _PyUnicode_GetPrimaryUTF8(sepobj, &stripset.length);
            stripset.kind = 0;
        }
        sep = &stripset;
    }
    unicode_scan reader;
    unicode_scan_init(&reader, self);
    if (reader.data != NULL) {
        Py_ssize_t left = 0, right = length;
        if (striptype != RIGHTSTRIP) {
            while (left < right && unicode_strip_member(
                       PyUnicode_READ(reader.kind, reader.data, left), sep)) {
                left++;
            }
        }
        if (striptype != LEFTSTRIP) {
            while (right > left && unicode_strip_member(
                       PyUnicode_READ(reader.kind, reader.data, right - 1), sep)) {
                right--;
            }
        }
        return PyUnicode_Substring(self, left, right);
    }
    Py_ssize_t size;
    const char *data = _PyUnicode_GetPrimaryUTF8(self, &size);
    const unsigned char *start = (const unsigned char *)data;
    const unsigned char *left = start, *right = start + size;
    if (striptype != RIGHTSTRIP) {
        while (left < right) {
            const unsigned char *next = left;
            if (!unicode_strip_member(unicode_utf8_next(&next), sep)) {
                break;
            }
            left = next;
            length--;
        }
    }
    if (striptype != LEFTSTRIP) {
        while (right > left) {
            const unsigned char *next = right;
            if (!unicode_strip_member(unicode_utf8_prev(&next), sep)) {
                break;
            }
            right = next;
            length--;
        }
    }
    return unicode_utf8_slice(self, data, size, left - start, right - start,
                              length);
}

PyObject *
_PyUnicode_XStrip(PyObject *self, int striptype, PyObject *sepobj)
{
    return unicode_strip_common(self, striptype, sepobj);
}

PyObject*
_PyUnicode_BinarySlice(PyObject *container, PyObject *start_o, PyObject *stop_o)
{
    assert(PyUnicode_CheckExact(container));
    Py_ssize_t len = PyUnicode_GET_LENGTH(container);
    Py_ssize_t istart, istop;
    if (!_PyEval_UnpackIndices(start_o, stop_o, len, &istart, &istop)) {
        return NULL;
    }
    return PyUnicode_Substring(container, istart, istop);
}

PyObject*
PyUnicode_Substring(PyObject *self, Py_ssize_t start, Py_ssize_t end)
{
    const unsigned char *data;
    int kind;
    Py_ssize_t length;

    length = PyUnicode_GET_LENGTH(self);
    end = Py_MIN(end, length);

    if (start == 0 && end == length)
        return unicode_result_unchanged(self);

    if (start < 0 || end < 0) {
        PyErr_SetString(PyExc_IndexError, "string index out of range");
        return NULL;
    }
    if (start >= length || end < start)
        _Py_RETURN_UNICODE_EMPTY();

    Py_ssize_t size;
    const char *utf8 = _PyUnicode_GetPrimaryUTF8(self, &size);
    if (utf8 != NULL) {
        const unsigned char *begin = unicode_utf8_at(self, utf8, size, length, start);
        const unsigned char *stop = unicode_utf8_at(self, utf8, size, length, end);
        return unicode_utf8_slice(self, utf8, size,
                                  begin - (const unsigned char *)utf8,
                                  stop - (const unsigned char *)utf8,
                                  end - start);
    }
    length = end - start;
    if (PyUnicode_IS_ASCII(self)) {
        data = PyUnicode_1BYTE_DATA(self);
        return _PyUnicode_FromASCII((const char*)(data + start), length);
    }
    else {
        kind = PyUnicode_KIND(self);
        data = PyUnicode_1BYTE_DATA(self);
        return PyUnicode_FromKindAndData(kind,
                                         data + kind * start,
                                         length);
    }
}

static PyObject *
do_strip(PyObject *self, int striptype)
{
    return unicode_strip_common(self, striptype, NULL);
}


static PyObject *
do_argstrip(PyObject *self, int striptype, PyObject *sep)
{
    if (sep != Py_None) {
        if (PyUnicode_Check(sep))
            return _PyUnicode_XStrip(self, striptype, sep);
        else {
            PyErr_Format(PyExc_TypeError,
                         "%s arg must be None or str",
                         STRIPNAME(striptype));
            return NULL;
        }
    }

    return do_strip(self, striptype);
}


/*[clinic input]
@permit_long_summary
str.strip as unicode_strip

    chars: object = None
    /

Return a copy of the string with leading and trailing whitespace removed.

If chars is given and not None, remove characters in chars instead.
[clinic start generated code]*/

static PyObject *
unicode_strip_impl(PyObject *self, PyObject *chars)
/*[clinic end generated code: output=ca19018454345d57 input=8bc6353450345fbd]*/
{
    return do_argstrip(self, BOTHSTRIP, chars);
}


/*[clinic input]
str.lstrip as unicode_lstrip

    chars: object = None
    /

Return a copy of the string with leading whitespace removed.

If chars is given and not None, remove characters in chars instead.
[clinic start generated code]*/

static PyObject *
unicode_lstrip_impl(PyObject *self, PyObject *chars)
/*[clinic end generated code: output=3b43683251f79ca7 input=529f9f3834448671]*/
{
    return do_argstrip(self, LEFTSTRIP, chars);
}


/*[clinic input]
str.rstrip as unicode_rstrip

    chars: object = None
    /

Return a copy of the string with trailing whitespace removed.

If chars is given and not None, remove characters in chars instead.
[clinic start generated code]*/

static PyObject *
unicode_rstrip_impl(PyObject *self, PyObject *chars)
/*[clinic end generated code: output=4a59230017cc3b7a input=62566c627916557f]*/
{
    return do_argstrip(self, RIGHTSTRIP, chars);
}


PyObject *
_PyUnicode_Repeat(PyObject *str, Py_ssize_t len)
{
    if (len < 1)
        _Py_RETURN_UNICODE_EMPTY();

    /* no repeat, return original string */
    if (len == 1)
        return unicode_result_unchanged(str);

    if (PyUnicode_GET_LENGTH(str) == 0) {
        _Py_RETURN_UNICODE_EMPTY();
    }
    _PyUnicodeUTF8View view;
    if (_PyUnicodeUTF8View_Init(&view, str) < 0) {
        return NULL;
    }
    if (view.size > PY_SSIZE_T_MAX / len) {
        unicode_utf8_views_clear(&view, 1);
        PyErr_SetString(PyExc_OverflowError, "repeated string is too long");
        return NULL;
    }
    int surrogates = 0;
    Py_UCS4 maxchar = unicode_utf8_metadata(str, &surrogates);
    char *out;
    PyObject *result = unicode_new_utf8(view.size * len,
        PyUnicode_GET_LENGTH(str) * len, maxchar, surrogates, &out);
    if (result != NULL) {
        _PyBytes_RepeatBuffer(out, view.size * len, view.data, view.size);
    }
    unicode_utf8_views_clear(&view, 1);
    return result;
}

PyObject *
PyUnicode_Replace(PyObject *str,
                  PyObject *substr,
                  PyObject *replstr,
                  Py_ssize_t maxcount)
{
    if (ensure_unicode(str) < 0 || ensure_unicode(substr) < 0 ||
            ensure_unicode(replstr) < 0)
        return NULL;
    return replace(str, substr, replstr, maxcount);
}

/*[clinic input]
str.replace as unicode_replace

    old: unicode
    new: unicode
    /
    count: Py_ssize_t = -1
        Maximum number of occurrences to replace.
        -1 (the default value) means replace all occurrences.

Return a copy with all occurrences of substring old replaced by new.

If count is given, only the first count occurrences are replaced.
If count is not specified or -1, then all occurrences are replaced.
[clinic start generated code]*/

static PyObject *
unicode_replace_impl(PyObject *self, PyObject *old, PyObject *new,
                     Py_ssize_t count)
/*[clinic end generated code: output=b63f1a8b5eebf448 input=d15a6886b05e2edc]*/
{
    return replace(self, old, new, count);
}

/* Return `self` without its prefix (direction < 0) or suffix, which is known
   to be equal to `affix`. */
static PyObject *
unicode_remove_affix(PyObject *self, PyObject *affix, int direction)
{
    Py_ssize_t length = PyUnicode_GET_LENGTH(self)
                        - PyUnicode_GET_LENGTH(affix);
    Py_ssize_t size, affix_size;
    const char *data = _PyUnicode_GetPrimaryUTF8(self, &size);
    if (data != NULL && length > 0
        && _PyUnicode_GetPrimaryUTF8(affix, &affix_size) != NULL) {
        /* Equal characters have the same size in bytes: no offset has to be
           computed from the index. */
        Py_ssize_t start = direction < 0 ? affix_size : 0;
        return unicode_utf8_slice(self, data, size, start,
                                  start + size - affix_size, length);
    }
    Py_ssize_t start = direction < 0 ? PyUnicode_GET_LENGTH(affix) : 0;
    return PyUnicode_Substring(self, start, start + length);
}

/*[clinic input]
str.removeprefix as unicode_removeprefix

    prefix: unicode
    /

Return a str with the given prefix string removed if present.

If the string starts with the prefix string, return
string[len(prefix):].  Otherwise, return a copy of the original
string.
[clinic start generated code]*/

static PyObject *
unicode_removeprefix_impl(PyObject *self, PyObject *prefix)
/*[clinic end generated code: output=f1e5945e9763bcb9 input=90d162724944bfa7]*/
{
    int match = tailmatch(self, prefix, 0, PY_SSIZE_T_MAX, -1);
    if (match == -1) {
        return NULL;
    }
    if (match) {
        return unicode_remove_affix(self, prefix, -1);
    }
    return unicode_result_unchanged(self);
}

/*[clinic input]
str.removesuffix as unicode_removesuffix

    suffix: unicode
    /

Return a str with the given suffix string removed if present.

If the string ends with the suffix string and that suffix is not
empty, return string[:-len(suffix)].  Otherwise, return a copy of
the original string.
[clinic start generated code]*/

static PyObject *
unicode_removesuffix_impl(PyObject *self, PyObject *suffix)
/*[clinic end generated code: output=d36629e227636822 input=6efc96152d4bfcd5]*/
{
    int match = tailmatch(self, suffix, 0, PY_SSIZE_T_MAX, +1);
    if (match == -1) {
        return NULL;
    }
    if (match) {
        return unicode_remove_affix(self, suffix, +1);
    }
    return unicode_result_unchanged(self);
}

static PyObject *
unicode_repr(PyObject *unicode)
{
    Py_ssize_t isize = PyUnicode_GET_LENGTH(unicode);
    unicode_scan reader;
    unicode_scan_init_inline(&reader, unicode);

    /* Compute length of output, quote characters, and
       maximum character */
    Py_ssize_t osize = 0;
    Py_ssize_t extra = 0;  /* UTF-8 continuation bytes of the output */
    Py_UCS4 maxch = 127;
    Py_ssize_t squote = 0;
    Py_ssize_t dquote = 0;
    for (Py_ssize_t i = 0; i < isize; i++) {
        Py_UCS4 ch = unicode_scan_next(&reader, i);
        Py_ssize_t incr = 1;
        switch (ch) {
        case '\'': squote++; break;
        case '"':  dquote++; break;
        case '\\': case '\t': case '\r': case '\n':
            incr = 2;
            break;
        default:
            /* Fast-path ASCII */
            if (ch < ' ' || ch == 0x7f)
                incr = 4; /* \xHH */
            else if (ch < 0x7f)
                ;
            else if (Py_UNICODE_ISPRINTABLE(ch)) {
                maxch = (ch > maxch) ? ch : maxch;
                extra += 1 + (ch >= 0x800) + (ch >= 0x10000);
            }
            else if (ch < 0x100)
                incr = 4; /* \xHH */
            else if (ch < 0x10000)
                incr = 6; /* \uHHHH */
            else
                incr = 10; /* \uHHHHHHHH */
        }
        if (osize > PY_SSIZE_T_MAX - incr) {
            PyErr_SetString(PyExc_OverflowError,
                            "string is too long to generate repr");
            return NULL;
        }
        osize += incr;
    }

    Py_UCS4 quote = '\'';
    int changed = (osize != isize);
    if (squote) {
        changed = 1;
        if (dquote)
            /* Both squote and dquote present. Use squote,
               and escape them */
            osize += squote;
        else
            quote = '"';
    }
    osize += 2;   /* quotes */

    if (extra > PY_SSIZE_T_MAX - osize) {
        PyErr_SetString(PyExc_OverflowError,
                        "string is too long to generate repr");
        return NULL;
    }
    Py_ssize_t olength = osize;
    osize += extra;  /* UTF-8 size */

    char *buffer;
    PyObject *repr = unicode_new_utf8(osize, olength, maxch, 0, &buffer);
    if (repr == NULL)
        return NULL;
    unsigned char *out = (unsigned char *)buffer;
    *out++ = quote;
    const char *data = _PyUnicode_GetPrimaryUTF8(unicode, NULL);
    if (!changed && data != NULL) {
        memcpy(out, data, osize - 2);
        out += osize - 2;
    }
    else {
        unicode_scan_init_inline(&reader, unicode);
        for (Py_ssize_t i = 0; i < isize; i++) {
            Py_UCS4 ch = unicode_scan_next(&reader, i);
            if (ch == quote || ch == '\\') {
                *out++ = '\\';
                *out++ = ch;
            }
            else if (ch == '\t' || ch == '\n' || ch == '\r') {
                *out++ = '\\';
                *out++ = ch == '\t' ? 't' : ch == '\n' ? 'n' : 'r';
            }
            else if (ch < 128 ? ch < 0x20 || ch == 0x7f
                              : !Py_UNICODE_ISPRINTABLE(ch)) {
                int digits = ch <= 0xff ? 2 : ch <= 0xffff ? 4 : 8;
                *out++ = '\\';
                *out++ = digits == 2 ? 'x' : digits == 4 ? 'u' : 'U';
                for (int j = 0; j < digits; j++) {
                    *out++ = Py_hexdigits[(ch >> (4 * (digits - j - 1))) & 15];
                }
            }
            else {
                out = _PyUnicode_WriteUTF8Char(out, ch);
            }
        }
    }
    *out++ = quote;
    assert(out == (unsigned char *)buffer + osize);

    assert(_PyUnicode_CheckConsistency(repr, 1));
    return repr;
}

/*[clinic input]
@permit_long_summary
str.rfind as unicode_rfind = str.count

Return the highest index in S where substring sub is found, such that sub is contained within S[start:end].

Optional arguments start and end are interpreted as in slice
notation.  Return -1 on failure.
[clinic start generated code]*/

static Py_ssize_t
unicode_rfind_impl(PyObject *str, PyObject *substr, Py_ssize_t start,
                   Py_ssize_t end)
/*[clinic end generated code: output=880b29f01dd014c8 input=2e67789533baf2f5]*/
{
    Py_ssize_t result = any_find_slice(str, substr, start, end, -1);
    if (result < 0) {
        return -1;
    }
    return result;
}

/*[clinic input]
@permit_long_summary
str.rindex as unicode_rindex = str.count

Return the highest index in S where substring sub is found, such that sub is contained within S[start:end].

Optional arguments start and end are interpreted as in slice
notation.  Raises ValueError when the substring is not found.
[clinic start generated code]*/

static Py_ssize_t
unicode_rindex_impl(PyObject *str, PyObject *substr, Py_ssize_t start,
                    Py_ssize_t end)
/*[clinic end generated code: output=5f3aef124c867fe1 input=e29d446c8234c9d9]*/
{
    Py_ssize_t result = any_find_slice(str, substr, start, end, -1);
    if (result == -1) {
        PyErr_SetString(PyExc_ValueError, "substring not found");
    }
    else if (result < 0) {
        return -1;
    }
    return result;
}

/*[clinic input]
str.rjust as unicode_rjust

    width: Py_ssize_t
    fillchar: Py_UCS4 = ' '
    /

Return a right-justified string of length width.

Padding is done using the specified fill character (default is
a space).
[clinic start generated code]*/

static PyObject *
unicode_rjust_impl(PyObject *self, Py_ssize_t width, Py_UCS4 fillchar)
/*[clinic end generated code: output=804a1a57fbe8d5cf input=1256a8d659589907]*/
{
    if (PyUnicode_GET_LENGTH(self) >= width)
        return unicode_result_unchanged(self);

    return pad(self, width - PyUnicode_GET_LENGTH(self), 0, fillchar);
}

PyObject *
PyUnicode_Split(PyObject *s, PyObject *sep, Py_ssize_t maxsplit)
{
    if (ensure_unicode(s) < 0 || (sep != NULL && ensure_unicode(sep) < 0))
        return NULL;

    return unicode_split_common(s, sep, maxsplit, 0);
}

/*[clinic input]
@permit_long_summary
str.split as unicode_split

    sep: object = None
        The separator used to split the string.

        When set to None (the default value), will split on any
        whitespace character (including \n \r \t \f and spaces) and
        will discard empty strings from the result.
    maxsplit: Py_ssize_t = -1
        Maximum number of splits.
        -1 (the default value) means no limit.

Return a list of the substrings in the string, using sep as the separator string.

Splitting starts at the front of the string and works to the end.

Note, str.split() is mainly useful for data that has been
intentionally delimited.  With natural text that includes
punctuation, consider using the regular expression module.

[clinic start generated code]*/

static PyObject *
unicode_split_impl(PyObject *self, PyObject *sep, Py_ssize_t maxsplit)
/*[clinic end generated code: output=3a65b1db356948dc input=288cfd6bc8828f5a]*/
{
    if (sep == Py_None)
        return unicode_split_common(self, NULL, maxsplit, 0);
    if (PyUnicode_Check(sep))
        return unicode_split_common(self, sep, maxsplit, 0);

    PyErr_Format(PyExc_TypeError,
                 "must be str or None, not %.100s",
                 Py_TYPE(sep)->tp_name);
    return NULL;
}

static PyObject *
unicode_partition_common(PyObject *str_obj, PyObject *sep_obj, int reverse)
{
    if (ensure_unicode(str_obj) < 0 || ensure_unicode(sep_obj) < 0) {
        return NULL;
    }
    _PyUnicodeUTF8View views[2] = {{0}};
    PyObject *result = NULL;
    Py_ssize_t size = 0, sepsize = 0, pos = -1;
    if (!unicode_cannot_contain(str_obj, sep_obj)) {
        if (unicode_utf8_pair_init(views, str_obj, sep_obj) < 0) {
            return NULL;
        }
        size = views[0].size;
        sepsize = views[1].size;
        if (sepsize == 0) {
            PyErr_SetString(PyExc_ValueError, "empty separator");
            goto done;
        }
        pos = reverse
            ? utf8lib_rfind((const Py_UCS1 *)views[0].data, size,
                            (const Py_UCS1 *)views[1].data, sepsize, 0)
            : utf8lib_find((const Py_UCS1 *)views[0].data, size,
                           (const Py_UCS1 *)views[1].data, sepsize, 0);
    }
    if (pos < 0) {
        PyObject *empty = _PyUnicode_GetEmpty();
        result = reverse ? PyTuple_Pack(3, empty, empty, str_obj)
                         : PyTuple_Pack(3, str_obj, empty, empty);
        goto done;
    }
    /* Count the code points of the shorter part only: the length of the
       other one follows from the lengths of the string and the separator. */
    Py_ssize_t end = pos + sepsize;
    Py_ssize_t length = PyUnicode_GET_LENGTH(str_obj)
                        - PyUnicode_GET_LENGTH(sep_obj);
    const unsigned char *data = (const unsigned char *)views[0].data;
    Py_ssize_t left = pos <= size - end
        ? unicode_utf8_count(data, data + pos)
        : length - unicode_utf8_count(data + end, data + size);
    PyObject *before = unicode_utf8_slice(str_obj, views[0].data, size,
                                          0, pos, left);
    PyObject *after = unicode_utf8_slice(str_obj, views[0].data, size,
                                         end, size, length - left);
    if (before != NULL && after != NULL) {
        result = PyTuple_Pack(3, before, sep_obj, after);
    }
    Py_XDECREF(before);
    Py_XDECREF(after);
done:
    unicode_utf8_views_clear(views, 2);
    return result;
}

PyObject *
PyUnicode_Partition(PyObject *str_obj, PyObject *sep_obj)
{
    return unicode_partition_common(str_obj, sep_obj, 0);
}


PyObject *
PyUnicode_RPartition(PyObject *str_obj, PyObject *sep_obj)
{
    return unicode_partition_common(str_obj, sep_obj, 1);
}

/*[clinic input]
str.partition as unicode_partition

    sep: object
    /

Partition the string into three parts using the given separator.

This will search for the separator in the string.  If the separator
is found, returns a 3-tuple containing the part before the
separator, the separator itself, and the part after it.

If the separator is not found, returns a 3-tuple containing
the original string and two empty strings.
[clinic start generated code]*/

static PyObject *
unicode_partition(PyObject *self, PyObject *sep)
/*[clinic end generated code: output=e4ced7bd253ca3c4 input=e45faa8c26270cb1]*/
{
    return PyUnicode_Partition(self, sep);
}

/*[clinic input]
str.rpartition as unicode_rpartition = str.partition

Partition the string into three parts using the given separator.

This will search for the separator in the string, starting at the
end.  If the separator is found, returns a 3-tuple containing the
part before the separator, the separator itself, and the part after
it.

If the separator is not found, returns a 3-tuple containing two
empty strings and the original string.
[clinic start generated code]*/

static PyObject *
unicode_rpartition(PyObject *self, PyObject *sep)
/*[clinic end generated code: output=1aa13cf1156572aa input=53a7f8cb19975b7c]*/
{
    return PyUnicode_RPartition(self, sep);
}

PyObject *
PyUnicode_RSplit(PyObject *s, PyObject *sep, Py_ssize_t maxsplit)
{
    if (ensure_unicode(s) < 0 || (sep != NULL && ensure_unicode(sep) < 0))
        return NULL;

    return unicode_split_common(s, sep, maxsplit, 1);
}

/*[clinic input]
@permit_long_summary
str.rsplit as unicode_rsplit = str.split

Return a list of the substrings in the string, using sep as the separator string.

Splitting starts at the end of the string and works to the front.
[clinic start generated code]*/

static PyObject *
unicode_rsplit_impl(PyObject *self, PyObject *sep, Py_ssize_t maxsplit)
/*[clinic end generated code: output=c2b815c63bcabffc input=0f762e30d267fa83]*/
{
    if (sep == Py_None)
        return unicode_split_common(self, NULL, maxsplit, 1);
    if (PyUnicode_Check(sep))
        return unicode_split_common(self, sep, maxsplit, 1);

    PyErr_Format(PyExc_TypeError,
                 "must be str or None, not %.100s",
                 Py_TYPE(sep)->tp_name);
    return NULL;
}

/*[clinic input]
@permit_long_summary
str.splitlines as unicode_splitlines

    keepends: bool = False

Return a list of the lines in the string, breaking at line boundaries.

Line breaks are not included in the resulting list unless keepends
is given and true.
[clinic start generated code]*/

static PyObject *
unicode_splitlines_impl(PyObject *self, int keepends)
/*[clinic end generated code: output=f664dcdad153ec40 input=b45ea0f87645a06d]*/
{
    return PyUnicode_Splitlines(self, keepends);
}

static
PyObject *unicode_str(PyObject *self)
{
    return unicode_result_unchanged(self);
}

/*[clinic input]
@permit_long_summary
str.swapcase as unicode_swapcase

Convert uppercase characters to lowercase and lowercase characters to uppercase.
[clinic start generated code]*/

static PyObject *
unicode_swapcase_impl(PyObject *self)
/*[clinic end generated code: output=5d28966bf6d7b2af input=85bc39a9b4e8ee91]*/
{
    return case_operation(self, UNICODE_CASE_SWAP);
}

static int
unicode_maketrans_from_dict(PyObject *x, PyObject *newdict)
{
    PyObject *key, *value;
    Py_ssize_t i = 0;
    int res;
    while (PyDict_Next(x, &i, &key, &value)) {
        if (PyUnicode_Check(key)) {
            PyObject *newkey;
            if (PyUnicode_GET_LENGTH(key) != 1) {
                PyErr_SetString(PyExc_ValueError, "string keys in translate"
                                "table must be of length 1");
                return -1;
            }
            newkey = PyLong_FromLong(PyUnicode_READ_CHAR(key, 0));
            if (!newkey)
                return -1;
            res = PyDict_SetItem(newdict, newkey, value);
            Py_DECREF(newkey);
            if (res < 0)
                return -1;
        }
        else if (PyLong_Check(key)) {
            if (PyDict_SetItem(newdict, key, value) < 0)
                return -1;
        }
        else {
            PyErr_SetString(PyExc_TypeError, "keys in translate table must"
                            "be strings or integers");
            return -1;
        }
    }
    return 0;
}

/*[clinic input]

@staticmethod
str.maketrans as unicode_maketrans

  x: object

  y: unicode=NULL

  z: unicode=NULL

  /

Return a translation table usable for str.translate().

If there is only one argument, it must be a dictionary mapping
Unicode ordinals (integers) or characters to Unicode ordinals,
strings or None.  Character keys will be then converted to ordinals.
If there are two arguments, they must be strings of equal length,
and in the resulting dictionary, each character in x will be mapped
to the character at the same position in y.  If there is a third
argument, it must be a string, whose characters will be mapped to
None in the result.
[clinic start generated code]*/

static PyObject *
unicode_maketrans_impl(PyObject *x, PyObject *y, PyObject *z)
/*[clinic end generated code: output=a925c89452bd5881 input=66bc00a1b4258a6e]*/
{
    PyObject *new = NULL, *key, *value;
    Py_ssize_t i = 0;
    int res;

    new = PyDict_New();
    if (!new)
        return NULL;
    if (y != NULL) {
        unicode_scan x_reader, y_reader;

        /* x must be a string too, of equal length */
        if (!PyUnicode_Check(x)) {
            PyErr_SetString(PyExc_TypeError, "first maketrans argument must "
                            "be a string if there is a second argument");
            goto err;
        }
        if (PyUnicode_GET_LENGTH(x) != PyUnicode_GET_LENGTH(y)) {
            PyErr_SetString(PyExc_ValueError, "the first two maketrans "
                            "arguments must have equal length");
            goto err;
        }
        /* create entries for translating chars in x to those in y */
        unicode_scan_init(&x_reader, x);
        unicode_scan_init(&y_reader, y);
        for (i = 0; i < PyUnicode_GET_LENGTH(x); i++) {
            key = PyLong_FromLong(unicode_scan_next(&x_reader, i));
            if (!key)
                goto err;
            value = PyLong_FromLong(unicode_scan_next(&y_reader, i));
            if (!value) {
                Py_DECREF(key);
                goto err;
            }
            res = PyDict_SetItem(new, key, value);
            Py_DECREF(key);
            Py_DECREF(value);
            if (res < 0)
                goto err;
        }
        /* create entries for deleting chars in z */
        if (z != NULL) {
            unicode_scan z_reader;
            unicode_scan_init(&z_reader, z);
            for (i = 0; i < PyUnicode_GET_LENGTH(z); i++) {
                key = PyLong_FromLong(unicode_scan_next(&z_reader, i));
                if (!key)
                    goto err;
                res = PyDict_SetItem(new, key, Py_None);
                Py_DECREF(key);
                if (res < 0)
                    goto err;
            }
        }
    } else {
        /* x must be a dict */
        if (!PyAnyDict_CheckExact(x)) {
            PyErr_SetString(PyExc_TypeError, "if you give only one argument "
                            "to maketrans it must be a dict");
            goto err;
        }
        /* copy entries into the new dict, converting string keys to int keys */
        int errcode;
        Py_BEGIN_CRITICAL_SECTION(x);
        errcode = unicode_maketrans_from_dict(x, new);
        Py_END_CRITICAL_SECTION();
        if (errcode < 0)
            goto err;
    }
    return new;
  err:
    Py_DECREF(new);
    return NULL;
}

/*[clinic input]
@permit_long_summary
str.translate as unicode_translate

    table: object
        Translation table, which must be a mapping of Unicode ordinals
        to Unicode ordinals, strings, or None.
    /

Replace each character in the string using the given translation table.

The table must implement lookup/indexing via __getitem__, for
instance a dictionary or list.  If this operation raises
LookupError, the character is left untouched.  Characters mapped to
None are deleted.
[clinic start generated code]*/

static PyObject *
unicode_translate(PyObject *self, PyObject *table)
/*[clinic end generated code: output=3cb448ff2fd96bf3 input=48cf0efe06bc1b75]*/
{
    return _PyUnicode_TranslateCharmap(self, table, "ignore");
}

/*[clinic input]
str.upper as unicode_upper

Return a copy of the string converted to uppercase.
[clinic start generated code]*/

static PyObject *
unicode_upper_impl(PyObject *self)
/*[clinic end generated code: output=1b7ddd16bbcdc092 input=db3d55682dfe2e6c]*/
{
    if (PyUnicode_IS_ASCII(self))
        return ascii_upper_or_lower(self, 0);
    return case_operation(self, UNICODE_CASE_UPPER);
}

/*[clinic input]
@permit_long_summary
str.zfill as unicode_zfill

    width: Py_ssize_t
    /

Pad a numeric string with zeros on the left, to fill a field of the given width.

The string is never truncated.
[clinic start generated code]*/

static PyObject *
unicode_zfill_impl(PyObject *self, Py_ssize_t width)
/*[clinic end generated code: output=e13fb6bdf8e3b9df input=25a4ee0ea3e58ce0]*/
{
    Py_ssize_t fill;
    PyObject *u;

    if (PyUnicode_GET_LENGTH(self) >= width)
        return unicode_result_unchanged(self);

    fill = width - PyUnicode_GET_LENGTH(self);

    u = pad(self, fill, 0, '0');

    if (u == NULL)
        return NULL;

    /* pad() returns ASCII or primary UTF-8 storage. Leading zeros and
       a sign are single-byte characters, so fill is also a byte offset. */
    char *utf8 = (char *)_PyUnicode_GetPrimaryUTF8(u, NULL);
    assert(utf8 != NULL);
    if (utf8[fill] == '+' || utf8[fill] == '-') {
        /* move sign to beginning of string */
        utf8[0] = utf8[fill];
        utf8[fill] = '0';
    }
    assert(_PyUnicode_CheckConsistency(u, 1));
    return u;
}

/*[clinic input]
@permit_long_summary
@text_signature "($self, prefix[, start[, end]], /)"
str.startswith as unicode_startswith

    prefix as subobj: object
        A string or a tuple of strings to try.
    start: slice_index(accept={int, NoneType}, c_default='0') = None
        Optional start position. Default: start of the string.
    end: slice_index(accept={int, NoneType}, c_default='PY_SSIZE_T_MAX') = None
        Optional stop position. Default: end of the string.
    /

Return True if the string starts with the specified prefix, False otherwise.
[clinic start generated code]*/

static PyObject *
unicode_startswith_impl(PyObject *self, PyObject *subobj, Py_ssize_t start,
                        Py_ssize_t end)
/*[clinic end generated code: output=4bd7cfd0803051d4 input=766bdbd33df251dc]*/
{
    if (PyTuple_Check(subobj)) {
        Py_ssize_t i;
        for (i = 0; i < PyTuple_GET_SIZE(subobj); i++) {
            PyObject *substring = PyTuple_GET_ITEM(subobj, i);
            if (!PyUnicode_Check(substring)) {
                PyErr_Format(PyExc_TypeError,
                             "tuple for startswith must only contain str, "
                             "not %.100s",
                             Py_TYPE(substring)->tp_name);
                return NULL;
            }
            int result = tailmatch(self, substring, start, end, -1);
            if (result < 0) {
                return NULL;
            }
            if (result) {
                Py_RETURN_TRUE;
            }
        }
        /* nothing matched */
        Py_RETURN_FALSE;
    }
    if (!PyUnicode_Check(subobj)) {
        PyErr_Format(PyExc_TypeError,
                     "startswith first arg must be str or "
                     "a tuple of str, not %.100s", Py_TYPE(subobj)->tp_name);
        return NULL;
    }
    int result = tailmatch(self, subobj, start, end, -1);
    if (result < 0) {
        return NULL;
    }
    return PyBool_FromLong(result);
}


/*[clinic input]
@permit_long_summary
@text_signature "($self, suffix[, start[, end]], /)"
str.endswith as unicode_endswith

    suffix as subobj: object
        A string or a tuple of strings to try.
    start: slice_index(accept={int, NoneType}, c_default='0') = None
        Optional start position. Default: start of the string.
    end: slice_index(accept={int, NoneType}, c_default='PY_SSIZE_T_MAX') = None
        Optional stop position. Default: end of the string.
    /

Return True if the string ends with the specified suffix, False otherwise.
[clinic start generated code]*/

static PyObject *
unicode_endswith_impl(PyObject *self, PyObject *subobj, Py_ssize_t start,
                      Py_ssize_t end)
/*[clinic end generated code: output=cce6f8ceb0102ca9 input=b66bf6d5547ba1aa]*/
{
    if (PyTuple_Check(subobj)) {
        Py_ssize_t i;
        for (i = 0; i < PyTuple_GET_SIZE(subobj); i++) {
            PyObject *substring = PyTuple_GET_ITEM(subobj, i);
            if (!PyUnicode_Check(substring)) {
                PyErr_Format(PyExc_TypeError,
                             "tuple for endswith must only contain str, "
                             "not %.100s",
                             Py_TYPE(substring)->tp_name);
                return NULL;
            }
            int result = tailmatch(self, substring, start, end, +1);
            if (result < 0) {
                return NULL;
            }
            if (result) {
                Py_RETURN_TRUE;
            }
        }
        Py_RETURN_FALSE;
    }
    if (!PyUnicode_Check(subobj)) {
        PyErr_Format(PyExc_TypeError,
                     "endswith first arg must be str or "
                     "a tuple of str, not %.100s", Py_TYPE(subobj)->tp_name);
        return NULL;
    }
    int result = tailmatch(self, subobj, start, end, +1);
    if (result < 0) {
        return NULL;
    }
    return PyBool_FromLong(result);
}


#include "stringlib/unicode_format.h"

PyDoc_STRVAR(format__doc__,
             "format($self, /, *args, **kwargs)\n\
--\n\
\n\
Return a formatted version of the string, using substitutions from args and kwargs.\n\
The substitutions are identified by braces ('{' and '}').");

PyDoc_STRVAR(format_map__doc__,
             "format_map($self, mapping, /)\n\
--\n\
\n\
Return a formatted version of the string, using substitutions from mapping.\n\
The substitutions are identified by braces ('{' and '}').");

/*[clinic input]
@permit_long_summary
str.__format__ as unicode___format__

    format_spec: unicode
    /

Return a formatted version of the string as described by format_spec.
[clinic start generated code]*/

static PyObject *
unicode___format___impl(PyObject *self, PyObject *format_spec)
/*[clinic end generated code: output=45fceaca6d2ba4c8 input=77a2a19f3f7969f2]*/
{
    _PyUnicodeWriter writer;
    int ret;

    _PyUnicodeWriter_Init(&writer);
    ret = _PyUnicode_FormatAdvancedWriter(&writer,
                                          self, format_spec, 0,
                                          PyUnicode_GET_LENGTH(format_spec));
    if (ret == -1) {
        _PyUnicodeWriter_Dealloc(&writer);
        return NULL;
    }
    return _PyUnicodeWriter_Finish(&writer);
}

/*[clinic input]
str.__sizeof__ as unicode_sizeof

Return the size of the string in memory, in bytes.
[clinic start generated code]*/

static PyObject *
unicode_sizeof_impl(PyObject *self)
/*[clinic end generated code: output=6dbc2f5a408b6d4f input=6dd011c108e33fb0]*/
{
    Py_ssize_t size;

    /* If it's a compact object, account for base structure +
       character data. */
    if (PyUnicode_IS_COMPACT_ASCII(self)) {
        size = sizeof(PyASCIIObject) + PyUnicode_GET_LENGTH(self) + 1;
    }
    else if (_PyASCIIObject_CAST(self)->state.utf8_storage) {
        PyCompactUnicodeObject *u = _PyCompactUnicodeObject_CAST(self);
        size = PyUnicode_IS_COMPACT(self)
            ? sizeof(*u) + u->utf8_length + 1
            : sizeof(PyUnicodeObject) + u->utf8_length + 1;
        if (unicode_cached_fsr(self) != NULL) {
            size += (PyUnicode_GET_LENGTH(self) + 1) * PyUnicode_KIND(self);
        }
        size += unicode_index_size(self);
    }
    else {
        /* If it is a two-block object, account for base object, and
           for character block if present. */
        size = sizeof(PyUnicodeObject);
        if (_PyUnicode_DATA_ANY(self))
            size += (PyUnicode_GET_LENGTH(self) + 1) *
                PyUnicode_KIND(self);
    }
    if (_PyUnicode_HAS_UTF8_MEMORY(self)) {
        size += sizeof(PyCompactUnicodeObject)
                + PyUnicode_UTF8_LENGTH(self) + 1
                + unicode_index_size(unicode_utf8_object(self));
    }

    return PyLong_FromSsize_t(size);
}

static PyObject *
unicode_getnewargs(PyObject *v, PyObject *Py_UNUSED(ignored))
{
    PyObject *copy = _PyUnicode_Copy(v);
    if (!copy)
        return NULL;
    return Py_BuildValue("(N)", copy);
}

/*
This function searchs the longest common leading whitespace
of all lines in the [src, end).
It returns the length of the common leading whitespace and sets `output` to
point to the beginning of the common leading whitespace if length > 0.
*/
static Py_ssize_t
search_longest_common_leading_whitespace(
    const char *const src,
    const char *const end,
    const char **output)
{
    // [_start, _start + _len)
    // describes the current longest common leading whitespace
    const char *_start = NULL;
    Py_ssize_t _len = 0;

    for (const char *iter = src; iter < end; ++iter) {
        const char *line_start = iter;
        const char *leading_whitespace_end = NULL;

        // scan the whole line
        while (iter < end && *iter != '\n') {
            if (!leading_whitespace_end && *iter != ' ' && *iter != '\t') {
                /* `iter` points to the first non-whitespace character
                   in this line */
                if (iter == line_start) {
                    // some line has no indent, fast exit!
                    return 0;
                }
                leading_whitespace_end = iter;
            }
            ++iter;
        }

        // if this line has all white space, skip it
        if (!leading_whitespace_end) {
            continue;
        }

        if (!_start) {
            // update the first leading whitespace
            _start = line_start;
            _len = leading_whitespace_end - line_start;
            assert(_len > 0);
        }
        else {
            /* We then compare with the current longest leading whitespace.

               [line_start, leading_whitespace_end) is the leading
               whitespace of this line,

               [_start, _start + _len) is the leading whitespace of the
               current longest leading whitespace. */
            Py_ssize_t new_len = 0;
            const char *_iter = _start, *line_iter = line_start;

            while (_iter < _start + _len && line_iter < leading_whitespace_end
                   && *_iter == *line_iter)
            {
                ++_iter;
                ++line_iter;
                ++new_len;
            }

            _len = new_len;
            if (_len == 0) {
                // No common things now, fast exit!
                return 0;
            }
        }
    }

    assert(_len >= 0);
    if (_len > 0) {
        *output = _start;
    }
    return _len;
}

/* Dedent a string.
   Intended to dedent Python source. Unlike `textwrap.dedent`, this
   only supports spaces and tabs and doesn't normalize empty lines.
   Return a new reference on success, NULL with exception set on error.
   */
PyObject *
_PyUnicode_Dedent(PyObject *unicode)
{
    Py_ssize_t src_len = 0;
    const char *src = PyUnicode_AsUTF8AndSize(unicode, &src_len);
    if (!src) {
        return NULL;
    }
    assert(src_len >= 0);
    if (src_len == 0) {
        return Py_NewRef(unicode);
    }

    const char *const end = src + src_len;

    // [whitespace_start, whitespace_start + whitespace_len)
    // describes the current longest common leading whitespace
    const char *whitespace_start = NULL;
    Py_ssize_t whitespace_len = search_longest_common_leading_whitespace(
        src, end, &whitespace_start);

    if (whitespace_len == 0) {
        return Py_NewRef(unicode);
    }

    // now we should trigger a dedent
    char *dest = PyMem_Malloc(src_len);
    if (!dest) {
        PyErr_NoMemory();
        return NULL;
    }
    char *dest_iter = dest;

    for (const char *iter = src; iter < end; ++iter) {
        const char *line_start = iter;
        bool in_leading_space = true;

        // iterate over a line to find the end of a line
        while (iter < end && *iter != '\n') {
            if (in_leading_space && *iter != ' ' && *iter != '\t') {
                in_leading_space = false;
            }
            ++iter;
        }

        // invariant: *iter == '\n' or iter == end
        bool append_newline = iter < end;

        // if this line has all white space, write '\n' and continue
        if (in_leading_space && append_newline) {
            *dest_iter++ = '\n';
            continue;
        }

        /* copy [new_line_start + whitespace_len, iter) to buffer, then
            conditionally append '\n' */

        Py_ssize_t new_line_len = iter - line_start - whitespace_len;
        assert(new_line_len >= 0);
        memcpy(dest_iter, line_start + whitespace_len, new_line_len);

        dest_iter += new_line_len;

        if (append_newline) {
            *dest_iter++ = '\n';
        }
    }

    PyObject *res = PyUnicode_FromStringAndSize(dest, dest_iter - dest);
    PyMem_Free(dest);
    return res;
}

static PyMethodDef unicode_methods[] = {
    UNICODE_ENCODE_METHODDEF
    UNICODE_REPLACE_METHODDEF
    UNICODE_SPLIT_METHODDEF
    UNICODE_RSPLIT_METHODDEF
    UNICODE_JOIN_METHODDEF
    UNICODE_CAPITALIZE_METHODDEF
    UNICODE_CASEFOLD_METHODDEF
    UNICODE_TITLE_METHODDEF
    UNICODE_CENTER_METHODDEF
    UNICODE_COUNT_METHODDEF
    UNICODE_EXPANDTABS_METHODDEF
    UNICODE_FIND_METHODDEF
    UNICODE_PARTITION_METHODDEF
    UNICODE_INDEX_METHODDEF
    UNICODE_LJUST_METHODDEF
    UNICODE_LOWER_METHODDEF
    UNICODE_LSTRIP_METHODDEF
    UNICODE_RFIND_METHODDEF
    UNICODE_RINDEX_METHODDEF
    UNICODE_RJUST_METHODDEF
    UNICODE_RSTRIP_METHODDEF
    UNICODE_RPARTITION_METHODDEF
    UNICODE_SPLITLINES_METHODDEF
    UNICODE_STRIP_METHODDEF
    UNICODE_SWAPCASE_METHODDEF
    UNICODE_TRANSLATE_METHODDEF
    UNICODE_UPPER_METHODDEF
    UNICODE_STARTSWITH_METHODDEF
    UNICODE_ENDSWITH_METHODDEF
    UNICODE_REMOVEPREFIX_METHODDEF
    UNICODE_REMOVESUFFIX_METHODDEF
    UNICODE_ISASCII_METHODDEF
    UNICODE_ISLOWER_METHODDEF
    UNICODE_ISUPPER_METHODDEF
    UNICODE_ISTITLE_METHODDEF
    UNICODE_ISSPACE_METHODDEF
    UNICODE_ISDECIMAL_METHODDEF
    UNICODE_ISDIGIT_METHODDEF
    UNICODE_ISNUMERIC_METHODDEF
    UNICODE_ISALPHA_METHODDEF
    UNICODE_ISALNUM_METHODDEF
    UNICODE_ISIDENTIFIER_METHODDEF
    UNICODE_ISPRINTABLE_METHODDEF
    UNICODE_ZFILL_METHODDEF
    {"format", _PyCFunction_CAST(do_string_format), METH_VARARGS | METH_KEYWORDS, format__doc__},
    {"format_map", do_string_format_map, METH_O, format_map__doc__},
    UNICODE___FORMAT___METHODDEF
    UNICODE_MAKETRANS_METHODDEF
    UNICODE_SIZEOF_METHODDEF
    {"__getnewargs__",  unicode_getnewargs, METH_NOARGS},
    {NULL, NULL}
};

static PyObject *
unicode_mod(PyObject *v, PyObject *w)
{
    if (!PyUnicode_Check(v))
        Py_RETURN_NOTIMPLEMENTED;
    return PyUnicode_Format(v, w);
}

static PyNumberMethods unicode_as_number = {
    0,              /*nb_add*/
    0,              /*nb_subtract*/
    0,              /*nb_multiply*/
    unicode_mod,            /*nb_remainder*/
};

static PySequenceMethods unicode_as_sequence = {
    unicode_length,     /* sq_length */
    PyUnicode_Concat,   /* sq_concat */
    _PyUnicode_Repeat,  /* sq_repeat */
    unicode_getitem,    /* sq_item */
    0,                  /* sq_slice */
    0,                  /* sq_ass_item */
    0,                  /* sq_ass_slice */
    PyUnicode_Contains, /* sq_contains */
};

/* Copy one character of 1 to 4 bytes: a memcpy() call would cost more. */
static inline void
utf8_copy_char(char *out, const unsigned char *p, int width)
{
    out[0] = p[0];
    if (width > 1) {
        out[1] = p[1];
        if (width > 2) {
            out[2] = p[2];
            if (width > 3) {
                out[3] = p[3];
            }
        }
    }
}

static PyObject*
unicode_subscript(PyObject* self, PyObject* item)
{
    if (_PyIndex_Check(item)) {
        Py_ssize_t i = PyNumber_AsSsize_t(item, PyExc_IndexError);
        if (i == -1 && PyErr_Occurred())
            return NULL;
        if (i < 0)
            i += PyUnicode_GET_LENGTH(self);
        return unicode_getitem(self, i);
    } else if (PySlice_Check(item)) {
        Py_ssize_t start, stop, step, slicelength, i;
        size_t cur;
        PyObject *result;
        const void *src_data;
        void *dest_data;
        int src_kind, dest_kind;
        Py_UCS4 ch, max_char, kind_limit;

        if (PySlice_Unpack(item, &start, &stop, &step) < 0) {
            return NULL;
        }
        slicelength = PySlice_AdjustIndices(PyUnicode_GET_LENGTH(self),
                                            &start, &stop, step);

        if (slicelength <= 0) {
            _Py_RETURN_UNICODE_EMPTY();
        } else if (start == 0 && step == 1 &&
                   slicelength == PyUnicode_GET_LENGTH(self)) {
            return unicode_result_unchanged(self);
        } else if (step == 1) {
            return PyUnicode_Substring(self,
                                       start, start + slicelength);
        }
        if (_PyASCIIObject_CAST(self)->state.utf8_storage &&
            !PyUnicode_IS_ASCII(self)) {
            /* Copy the selected code points from the UTF-8 data.  Small
               steps walk from one code point to the next selected one. */
            const unsigned char *data =
                (const unsigned char *)unicode_utf8_data(self);
            Py_ssize_t size = _PyCompactUnicodeObject_CAST(self)->utf8_length;
            if (slicelength < size / 4) {
                size = slicelength * 4;
            }
            char *buffer = PyMem_Malloc(size + 1);
            if (buffer == NULL) {
                return PyErr_NoMemory();
            }
            char *out = buffer;
            if (step == -1) {
                /* Read forwards and write backwards. */
                const unsigned char *p = data
                    + unicode_utf8_offset(self, start + 1 - slicelength);
                const unsigned char *end = data
                    + unicode_utf8_offset(self, start + 1);
                size = end - p;
                for (out += size; p < end;) {
                    int width = unicode_utf8_width(*p);
                    out -= width;
                    utf8_copy_char(out, p, width);
                    p += width;
                }
                result = _PyUnicode_FromValidatedUTF8(buffer, size,
                                                      slicelength);
                PyMem_Free(buffer);
                return result;
            }
            const unsigned char *p = data + unicode_utf8_offset(self, start);
            for (cur = start, i = 0; ; ) {
                int width = unicode_utf8_width(*p);
                utf8_copy_char(out, p, width);
                out += width;
                if (++i == slicelength) {
                    break;
                }
                cur += step;
                if (0 < step && step <= 16) {
                    p += width;
                    for (Py_ssize_t k = 1; k < step; k++) {
                        p += unicode_utf8_width(*p);
                    }
                }
                else if (-16 <= step && step < 0) {
                    for (Py_ssize_t k = 0; k > step; k--) {
                        do { p--; } while ((*p & 0xc0) == 0x80);
                    }
                }
                else {
                    p = data + unicode_utf8_offset(self, cur);
                }
            }
            result = _PyUnicode_FromValidatedUTF8(buffer, out - buffer,
                                                  slicelength);
            PyMem_Free(buffer);
            return result;
        }
        /* General case */
        src_kind = PyUnicode_KIND(self);
        src_data = PyUnicode_DATA(self);
        if (!PyUnicode_IS_ASCII(self)) {
            kind_limit = kind_maxchar_limit(src_kind);
            max_char = 0;
            for (cur = start, i = 0; i < slicelength; cur += step, i++) {
                ch = PyUnicode_READ(src_kind, src_data, cur);
                if (ch > max_char) {
                    max_char = ch;
                    if (max_char >= kind_limit)
                        break;
                }
            }
        }
        else
            max_char = 127;
        result = PyUnicode_New(slicelength, max_char);
        if (result == NULL)
            return NULL;
        dest_kind = PyUnicode_KIND(result);
        dest_data = PyUnicode_DATA(result);

        for (cur = start, i = 0; i < slicelength; cur += step, i++) {
            Py_UCS4 ch = PyUnicode_READ(src_kind, src_data, cur);
            PyUnicode_WRITE(dest_kind, dest_data, i, ch);
        }
        assert(_PyUnicode_CheckConsistency(result, 1));
        return unicode_result(result);
    } else {
        PyErr_Format(PyExc_TypeError, "string indices must be integers, not '%.200s'",
                     Py_TYPE(item)->tp_name);
        return NULL;
    }
}

static PyMappingMethods unicode_as_mapping = {
    unicode_length,     /* mp_length */
    unicode_subscript,  /* mp_subscript */
    0,                  /* mp_ass_subscript */
};


static PyObject *
unicode_subtype_new(PyTypeObject *type, PyObject *unicode);

/*[clinic input]
@classmethod
str.__new__ as unicode_new

    object as x: object = NULL
    encoding: str = NULL
    errors: str = NULL

[clinic start generated code]*/

static PyObject *
unicode_new_impl(PyTypeObject *type, PyObject *x, const char *encoding,
                 const char *errors)
/*[clinic end generated code: output=fc72d4878b0b57e9 input=e81255e5676d174e]*/
{
    PyObject *unicode;
    if (x == NULL) {
        unicode = _PyUnicode_GetEmpty();
    }
    else if (encoding == NULL && errors == NULL) {
        unicode = PyObject_Str(x);
    }
    else {
        unicode = PyUnicode_FromEncodedObject(x, encoding, errors);
    }

    if (unicode != NULL && type != &PyUnicode_Type) {
        Py_SETREF(unicode, unicode_subtype_new(type, unicode));
    }
    return unicode;
}

static const char *
arg_as_utf8(PyObject *obj, const char *name)
{
    if (!PyUnicode_Check(obj)) {
        PyErr_Format(PyExc_TypeError,
                     "str() argument '%s' must be str, not %T",
                     name, obj);
        return NULL;
    }
    return _PyUnicode_AsUTF8NoNUL(obj);
}

static PyObject *
unicode_vectorcall(PyObject *type, PyObject *const *args,
                   size_t nargsf, PyObject *kwnames)
{
    assert(Py_Is(_PyType_CAST(type), &PyUnicode_Type));

    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (kwnames != NULL && PyTuple_GET_SIZE(kwnames) != 0) {
        // Fallback to unicode_new()
        PyObject *tuple = PyTuple_FromArray(args, nargs);
        if (tuple == NULL) {
            return NULL;
        }
        PyObject *dict = _PyStack_AsDict(args + nargs, kwnames);
        if (dict == NULL) {
            Py_DECREF(tuple);
            return NULL;
        }
        PyObject *ret = unicode_new(_PyType_CAST(type), tuple, dict);
        Py_DECREF(tuple);
        Py_DECREF(dict);
        return ret;
    }
    if (!_PyArg_CheckPositional("str", nargs, 0, 3)) {
        return NULL;
    }
    if (nargs == 0) {
        return _PyUnicode_GetEmpty();
    }
    PyObject *object = args[0];
    if (nargs == 1) {
        return PyObject_Str(object);
    }
    const char *encoding = arg_as_utf8(args[1], "encoding");
    if (encoding == NULL) {
        return NULL;
    }
    const char *errors = NULL;
    if (nargs == 3) {
        errors = arg_as_utf8(args[2], "errors");
        if (errors == NULL) {
            return NULL;
        }
    }
    return PyUnicode_FromEncodedObject(object, encoding, errors);
}

static PyObject *
unicode_subtype_new(PyTypeObject *type, PyObject *unicode)
{
    assert(PyType_IsSubtype(type, &PyUnicode_Type));
    assert(_PyUnicode_CHECK(unicode));

    _PyUnicodeUTF8View view;
    if (_PyUnicodeUTF8View_Init(&view, unicode) < 0) {
        return NULL;
    }
    char *data = PyMem_Malloc((size_t)view.size + 1);
    if (data == NULL) {
        _PyUnicodeUTF8View_Clear(&view);
        return PyErr_NoMemory();
    }
    memcpy(data, view.data, view.size);
    data[view.size] = 0;
    Py_ssize_t size = view.size;
    _PyUnicodeUTF8View_Clear(&view);

    PyObject *self = type->tp_alloc(type, 0);
    if (self == NULL) {
        PyMem_Free(data);
        return NULL;
    }
    /* ASCII already shares its UTF-8 and fixed-width representation. */
    Py_UCS4 maxchar = 127;
    int surrogates = 0;
    if (!PyUnicode_IS_ASCII(unicode)) {
        maxchar = unicode_utf8_metadata(unicode, &surrogates);
    }
    int ascii = maxchar < 128;
    _PyUnicode_LENGTH(self) = PyUnicode_GET_LENGTH(unicode);
    _PyUnicode_HASH(self) = _PyUnicode_HASH(unicode);
    _PyUnicode_STATE(self) = (struct _PyUnicodeObject_state) {
        .kind = maxchar < 256 ? 1 : maxchar < 65536 ? 2 : 4, .ascii = ascii,
        .utf8_storage = !ascii, .has_surrogates = surrogates,
    };
    PyCompactUnicodeObject *u = _PyCompactUnicodeObject_CAST(self);
    u->utf8_length = size;
    u->utf8 = ascii ? data : NULL;
    _PyUnicode_DATA_ANY(self) = data;
    assert(_PyUnicode_CheckConsistency(self, 1));
    return self;
}

static _PyObjectIndexPair
unicode_iteritem(PyObject *obj, Py_ssize_t index)
{
    if (PyUnicode_IS_COMPACT_ASCII(obj)) {
        /* The cursor is the index of the character. */
        if (index >= PyUnicode_GET_LENGTH(obj)) {
            return (_PyObjectIndexPair) { .object = NULL, .index = index };
        }
        const Py_UCS1 *data = (const Py_UCS1 *)(_PyASCIIObject_CAST(obj) + 1);
        return (_PyObjectIndexPair) {
            .object = (PyObject *)&_Py_SINGLETON(strings).ascii[data[index]],
            .index = index + 1
        };
    }
    /* Both virtual iterators and _PyUnicode_Next use an opaque cursor. */
    Py_UCS4 ch;
    if (!_PyUnicode_Next(obj, &index, &ch)) {
        return (_PyObjectIndexPair) { .object = NULL, .index = index };
    }
    PyObject *result = unicode_char(ch);
    return (_PyObjectIndexPair) {
        .object = result, .index = result == NULL ? -1 : index
    };
}

void
_PyUnicode_ExactDealloc(PyObject *op)
{
    assert(PyUnicode_CheckExact(op));
    unicode_dealloc(op);
}

PyDoc_STRVAR(unicode_doc,
"str(object='') -> str\n\
str(bytes_or_buffer[, encoding[, errors]]) -> str\n\
\n\
Create a new string object from the given object. If encoding or\n\
errors is specified, then the object must expose a data buffer\n\
that will be decoded using the given encoding and error handler.\n\
Otherwise, returns the result of object.__str__() (if defined)\n\
or repr(object).\n\
encoding defaults to 'utf-8'.\n\
errors defaults to 'strict'.");

static PyObject *unicode_iter(PyObject *seq);

PyTypeObject PyUnicode_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "str",                        /* tp_name */
    sizeof(PyUnicodeObject),      /* tp_basicsize */
    0,                            /* tp_itemsize */
    /* Slots */
    unicode_dealloc,              /* tp_dealloc */
    0,                            /* tp_vectorcall_offset */
    0,                            /* tp_getattr */
    0,                            /* tp_setattr */
    0,                            /* tp_as_async */
    unicode_repr,                 /* tp_repr */
    &unicode_as_number,           /* tp_as_number */
    &unicode_as_sequence,         /* tp_as_sequence */
    &unicode_as_mapping,          /* tp_as_mapping */
    unicode_hash,                 /* tp_hash*/
    0,                            /* tp_call*/
    unicode_str,                  /* tp_str */
    PyObject_GenericGetAttr,      /* tp_getattro */
    0,                            /* tp_setattro */
    0,                            /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
        Py_TPFLAGS_UNICODE_SUBCLASS |
        _Py_TPFLAGS_MATCH_SELF, /* tp_flags */
    unicode_doc,                  /* tp_doc */
    0,                            /* tp_traverse */
    0,                            /* tp_clear */
    PyUnicode_RichCompare,        /* tp_richcompare */
    0,                            /* tp_weaklistoffset */
    unicode_iter,                 /* tp_iter */
    0,                            /* tp_iternext */
    unicode_methods,              /* tp_methods */
    0,                            /* tp_members */
    0,                            /* tp_getset */
    0,                            /* tp_base */
    0,                            /* tp_dict */
    0,                            /* tp_descr_get */
    0,                            /* tp_descr_set */
    0,                            /* tp_dictoffset */
    0,                            /* tp_init */
    0,                            /* tp_alloc */
    unicode_new,                  /* tp_new */
    PyObject_Free,                /* tp_free */
    .tp_version_tag = _Py_TYPE_VERSION_STR,
    .tp_vectorcall = unicode_vectorcall,
    ._tp_iteritem = unicode_iteritem,
};

/* Initialize the Unicode implementation */

static void
_init_global_state(void)
{
    static int initialized = 0;
    if (initialized) {
        return;
    }
    initialized = 1;

    /* initialize the linebreak bloom filter */
    const Py_UCS2 linebreak[] = {
        0x000A, /* LINE FEED */
        0x000D, /* CARRIAGE RETURN */
        0x001C, /* FILE SEPARATOR */
        0x001D, /* GROUP SEPARATOR */
        0x001E, /* RECORD SEPARATOR */
        0x0085, /* NEXT LINE */
        0x2028, /* LINE SEPARATOR */
        0x2029, /* PARAGRAPH SEPARATOR */
    };
    BLOOM_MASK mask = 0;
    for (size_t i = 0; i < Py_ARRAY_LENGTH(linebreak); i++) {
        mask |= 1UL << (linebreak[i] & (BLOOM_WIDTH - 1));
    }
    bloom_linebreak = mask;
}

void
_PyUnicode_InitState(PyInterpreterState *interp)
{
    if (!_Py_IsMainInterpreter(interp)) {
        return;
    }
    _init_global_state();
}


PyStatus
_PyUnicode_InitGlobalObjects(PyInterpreterState *interp)
{
    if (_Py_IsMainInterpreter(interp)) {
        PyStatus status = init_global_interned_strings(interp);
        if (_PyStatus_EXCEPTION(status)) {
            return status;
        }
    }
    assert(INTERNED_STRINGS);

    if (init_interned_dict(interp)) {
        PyErr_Clear();
        return _PyStatus_ERR("failed to create interned dict");
    }

    return _PyStatus_OK();
}


PyStatus
_PyUnicode_InitTypes(PyInterpreterState *interp)
{
    if (_PyStaticType_InitBuiltin(interp, &EncodingMapType) < 0) {
        goto error;
    }
    if (_PyStaticType_InitBuiltin(interp, &PyFieldNameIter_Type) < 0) {
        goto error;
    }
    if (_PyStaticType_InitBuiltin(interp, &PyFormatterIter_Type) < 0) {
        goto error;
    }
    return _PyStatus_OK();

error:
    return _PyStatus_ERR("Can't initialize unicode types");
}

static /* non-null */ PyObject*
intern_static(PyInterpreterState *interp, PyObject *s /* stolen */)
{
    // Note that this steals a reference to `s`, but in many cases that
    // stolen ref is returned, requiring no decref/incref.

    assert(s != NULL);
    assert(_PyUnicode_CHECK(s));
    assert(_PyUnicode_STATE(s).statically_allocated);
    assert(!PyUnicode_CHECK_INTERNED(s));

#ifdef Py_DEBUG
    /* We must not add process-global interned string if there's already a
     * per-interpreter interned_dict, which might contain duplicates.
     */
    PyObject *interned = get_interned_dict(interp);
    assert(interned == NULL);
#endif

    /* Look in the global cache first. */
    PyObject *r = (PyObject *)_Py_hashtable_get(INTERNED_STRINGS, s);
    /* We should only init each string once */
    assert(r == NULL);
    /* but just in case (for the non-debug build), handle this */
    if (r != NULL && r != s) {
        assert(_PyUnicode_STATE(r).interned == SSTATE_INTERNED_IMMORTAL_STATIC);
        assert(_PyUnicode_CHECK(r));
        Py_DECREF(s);
        return Py_NewRef(r);
    }

    if (_Py_hashtable_set(INTERNED_STRINGS, s, s) < 0) {
        Py_FatalError("failed to intern static string");
    }

    _PyUnicode_STATE(s).interned = SSTATE_INTERNED_IMMORTAL_STATIC;
    return s;
}

void
_PyUnicode_InternStatic(PyInterpreterState *interp, PyObject **p)
{
    // This should only be called as part of runtime initialization
    assert(!Py_IsInitialized());

    *p = intern_static(interp, *p);
    assert(*p);
}

static void
immortalize_interned(PyObject *s)
{
    assert(PyUnicode_CHECK_INTERNED(s) == SSTATE_INTERNED_MORTAL);
    assert(!_Py_IsImmortal(s));
#ifdef Py_REF_DEBUG
    /* The reference count value should be excluded from the RefTotal.
       The decrements to these objects will not be registered so they
       need to be accounted for in here. */
    for (Py_ssize_t i = 0; i < Py_REFCNT(s); i++) {
        _Py_DecRefTotal(_PyThreadState_GET());
    }
#endif
    _Py_SetImmortal(s);
    // The switch to SSTATE_INTERNED_IMMORTAL must be the last thing done here
    // to synchronize with the check in intern_common() that avoids locking if
    // the string is already immortal.
    FT_ATOMIC_STORE_UINT8(_PyUnicode_STATE(s).interned, SSTATE_INTERNED_IMMORTAL);
}

#ifdef Py_GIL_DISABLED
static bool
can_immortalize_safely(PyObject *s)
{
    if (_Py_IsOwnedByCurrentThread(s) || _Py_IsImmortal(s)) {
        return true;
    }
    Py_ssize_t shared = _Py_atomic_load_ssize(&s->ob_ref_shared);
    return _Py_REF_IS_MERGED(shared);
}
#endif

static /* non-null */ PyObject*
intern_common(PyInterpreterState *interp, PyObject *s /* stolen */,
              bool immortalize)
{
    // Note that this steals a reference to `s`, but in many cases that
    // stolen ref is returned, requiring no decref/incref.

#ifdef Py_DEBUG
    assert(s != NULL);
    assert(_PyUnicode_CHECK(s));
#else
    if (s == NULL || !PyUnicode_Check(s)) {
        return s;
    }
#endif

    /* If it's a subclass, we don't really know what putting
       it in the interned dict might do. */
    if (!PyUnicode_CheckExact(s)) {
        return s;
    }

    /* Is it already interned? */
    switch (PyUnicode_CHECK_INTERNED(s)) {
        case SSTATE_NOT_INTERNED:
            // no, go on
            break;
        case SSTATE_INTERNED_MORTAL:
#ifndef Py_GIL_DISABLED
            // yes but we might need to make it immortal
            if (immortalize) {
                immortalize_interned(s);
            }
            return s;
#else
            // not fully interned yet; fall through to the locking path
            break;
#endif
        default:
            // all done
            return s;
    }

    /* Statically allocated strings must be already interned. */
    assert(!_PyUnicode_STATE(s).statically_allocated);

#ifdef Py_GIL_DISABLED
    /* In the free-threaded build, all interned strings are immortal */
    immortalize = 1;
#endif

    /* If it's already immortal, intern it as such */
    if (_Py_IsImmortal(s)) {
        immortalize = 1;
    }

    /* if it's a short string, get the singleton */
    if (PyUnicode_GET_LENGTH(s) == 1 &&
                PyUnicode_KIND(s) == PyUnicode_1BYTE_KIND) {
        PyObject *r = LATIN1(PyUnicode_READ_CHAR(s, 0));
        assert(PyUnicode_CHECK_INTERNED(r));
        Py_DECREF(s);
        return r;
    }
#ifdef Py_DEBUG
    assert(!unicode_is_singleton(s));
#endif

    /* Hashing a FSR-primary string can fail.  INTERNED_STRINGS cannot report
       an error of its hash function. */
    if (unicode_hash(s) == -1) {
        PyErr_Clear();
        return s;
    }

    /* Look in the global cache now. */
    {
        PyObject *r = (PyObject *)_Py_hashtable_get(INTERNED_STRINGS, s);
        if (r != NULL) {
            assert(_PyUnicode_STATE(r).statically_allocated);
            assert(r != s);  // r must be statically_allocated; s is not
            Py_DECREF(s);
            return Py_NewRef(r);
        }
    }

    /* Do a setdefault on the per-interpreter cache. */
    PyObject *interned = get_interned_dict(interp);
    assert(interned != NULL);
#ifdef Py_GIL_DISABLED
#  define INTERN_MUTEX &_Py_INTERP_CACHED_OBJECT(interp, interned_mutex)
    // Lock-free fast path: check if there's already an interned copy that
    // is in its final immortal state.
    PyObject *r;
    int res = PyDict_GetItemRef(interned, s, &r);
    if (res < 0) {
        PyErr_Clear();
        return s;
    }
    if (res > 0) {
        unsigned int state = _Py_atomic_load_uint8(&_PyUnicode_STATE(r).interned);
        if (state == SSTATE_INTERNED_IMMORTAL) {
            Py_DECREF(s);
            return r;
        }
        // Not yet fully interned; fall through to the locking path.
        Py_DECREF(r);
    }
#endif

#ifdef Py_GIL_DISABLED
    // Immortalization writes to the refcount fields non-atomically. That
    // races with Py_INCREF / Py_DECREF on the thread that owns `s`. If we
    // don't own it (and its refcount hasn't been merged), intern a copy
    // we own instead.
    if (!can_immortalize_safely(s)) {
        PyObject *copy = _PyUnicode_Copy(s);
        if (copy == NULL) {
            PyErr_Clear();
            return s;
        }
        Py_DECREF(s);
        s = copy;
    }
#endif

    // Why _Py_LOCK_DONT_DETACH is used here: waiting for the interned mutex
    // must not detach the thread state. Extension code is expected to
    // detach before blocking on opaque external synchronization. However,
    // the lock used for C++ static initialization is hidden, making
    // that difficult, and it is common for C++ extensions to call
    // PyUnicode_InternFromString() from static initializers. Detaching here
    // can therefore deadlock: a stop-the-world pause may prevent the lock
    // owner from reattaching while the pause waits for another attached
    // thread blocked on the hidden lock.
    FT_MUTEX_LOCK_FLAGS(INTERN_MUTEX, _Py_LOCK_DONT_DETACH);
    PyObject *t;
    {
        int res = PyDict_SetDefaultRef(interned, s, s, &t);
        if (res < 0) {
            PyErr_Clear();
            FT_MUTEX_UNLOCK(INTERN_MUTEX);
            return s;
        }
        else if (res == 1) {
            // value was already present (not inserted)
            Py_DECREF(s);
            if (immortalize &&
                    PyUnicode_CHECK_INTERNED(t) == SSTATE_INTERNED_MORTAL) {
                immortalize_interned(t);
            }
            FT_MUTEX_UNLOCK(INTERN_MUTEX);
            return t;
        }
        else {
            // value was newly inserted
            assert (s == t);
            Py_DECREF(t);
        }
    }

    /* NOT_INTERNED -> INTERNED_MORTAL */

    assert(_PyUnicode_STATE(s).interned == SSTATE_NOT_INTERNED);

    if (!_Py_IsImmortal(s)) {
        /* The two references in interned dict (key and value) are not counted.
        unicode_dealloc() and _PyUnicode_ClearInterned() take care of this. */
        Py_DECREF(s);
        Py_DECREF(s);
    }
    FT_ATOMIC_STORE_UINT8(_PyUnicode_STATE(s).interned, SSTATE_INTERNED_MORTAL);

    /* INTERNED_MORTAL -> INTERNED_IMMORTAL (if needed) */

#ifdef Py_DEBUG
    if (_Py_IsImmortal(s)) {
        assert(immortalize);
    }
#endif
    if (immortalize) {
        immortalize_interned(s);
    }

    FT_MUTEX_UNLOCK(INTERN_MUTEX);
    return s;
}

void
_PyUnicode_InternImmortal(PyInterpreterState *interp, PyObject **p)
{
    *p = intern_common(interp, *p, 1);
    assert(*p);
}

void
_PyUnicode_InternMortal(PyInterpreterState *interp, PyObject **p)
{
    *p = intern_common(interp, *p, 0);
    assert(*p);
}


void
_PyUnicode_InternInPlace(PyInterpreterState *interp, PyObject **p)
{
    _PyUnicode_InternImmortal(interp, p);
    return;
}

void
PyUnicode_InternInPlace(PyObject **p)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyUnicode_InternMortal(interp, p);
}

// Public-looking name kept for the stable ABI; user should not call this:
PyAPI_FUNC(void) PyUnicode_InternImmortal(PyObject **);
void
PyUnicode_InternImmortal(PyObject **p)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyUnicode_InternImmortal(interp, p);
}

PyObject *
PyUnicode_InternFromString(const char *cp)
{
    PyObject *s = PyUnicode_FromString(cp);
    if (s == NULL) {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyUnicode_InternMortal(interp, &s);
    return s;
}


void
_PyUnicode_ClearInterned(PyInterpreterState *interp)
{
    PyObject *interned = get_interned_dict(interp);
    if (interned == NULL) {
        return;
    }
    assert(PyDict_CheckExact(interned));

    if (has_shared_intern_dict(interp)) {
        // the dict doesn't belong to this interpreter, skip the debug
        // checks on it and just clear the pointer to it
        clear_interned_dict(interp);
        return;
    }

#ifdef INTERNED_STATS
    fprintf(stderr, "releasing %zd interned strings\n",
            PyDict_GET_SIZE(interned));

    Py_ssize_t total_length = 0;
#endif
    Py_ssize_t pos = 0;
    PyObject *s, *ignored_value;
    while (PyDict_Next(interned, &pos, &s, &ignored_value)) {
        int shared = 0;
        switch (PyUnicode_CHECK_INTERNED(s)) {
        case SSTATE_INTERNED_IMMORTAL:
            /* Make immortal interned strings mortal again. */
            // Skip the Immortal Instance check and restore
            // the two references (key and value) ignored
            // by PyUnicode_InternInPlace().
            _Py_SetMortal(s, 2);
#ifdef Py_REF_DEBUG
            /* let's be pedantic with the ref total */
            _Py_IncRefTotal(_PyThreadState_GET());
            _Py_IncRefTotal(_PyThreadState_GET());
#endif
#ifdef INTERNED_STATS
            total_length += PyUnicode_GET_LENGTH(s);
#endif
            break;
        case SSTATE_INTERNED_IMMORTAL_STATIC:
            /* It is shared between interpreters, so we should unmark it
               only when this is the last interpreter in which it's
               interned.  We immortalize all the statically initialized
               strings during startup, so we can rely on the
               main interpreter to be the last one. */
            if (!_Py_IsMainInterpreter(interp)) {
                shared = 1;
            }
            break;
        case SSTATE_INTERNED_MORTAL:
            // Restore 2 references held by the interned dict; these will
            // be decref'd by clear_interned_dict's PyDict_Clear.
            _Py_RefcntAdd(s, 2);
#ifdef Py_REF_DEBUG
            /* let's be pedantic with the ref total */
            _Py_IncRefTotal(_PyThreadState_GET());
            _Py_IncRefTotal(_PyThreadState_GET());
#endif
            break;
        case SSTATE_NOT_INTERNED:
            _Py_FALLTHROUGH;
        default:
            Py_UNREACHABLE();
        }
        if (!shared) {
            FT_ATOMIC_STORE_UINT8_RELAXED(_PyUnicode_STATE(s).interned, SSTATE_NOT_INTERNED);
        }
    }
#ifdef INTERNED_STATS
    fprintf(stderr,
            "total length of all interned strings: %zd characters\n",
            total_length);
#endif

    struct _Py_unicode_state *state = &interp->unicode;
    struct _Py_unicode_ids *ids = &state->ids;
    for (Py_ssize_t i=0; i < ids->size; i++) {
        Py_XINCREF(ids->array[i]);
    }
    clear_interned_dict(interp);
    if (_Py_IsMainInterpreter(interp)) {
        clear_global_interned_strings();
    }
}


/********************* Unicode Iterator **************************/

typedef struct {
    PyObject_HEAD
    Py_ssize_t it_index;
    Py_ssize_t it_offset;
    PyObject *it_seq;    /* Set to NULL when iterator is exhausted */
} unicodeiterobject;

static void
unicodeiter_dealloc(PyObject *op)
{
    unicodeiterobject *it = (unicodeiterobject *)op;
    _PyObject_GC_UNTRACK(it);
    Py_XDECREF(it->it_seq);
    PyObject_GC_Del(it);
}

static int
unicodeiter_traverse(PyObject *op, visitproc visit, void *arg)
{
    unicodeiterobject *it = (unicodeiterobject *)op;
    Py_VISIT(it->it_seq);
    return 0;
}

static PyObject *
unicodeiter_next(PyObject *op)
{
    unicodeiterobject *it = (unicodeiterobject *)op;
    PyObject *seq;

    assert(it != NULL);
    seq = it->it_seq;
    if (seq == NULL)
        return NULL;
    assert(_PyUnicode_CHECK(seq));

    if (it->it_index < PyUnicode_GET_LENGTH(seq)) {
        Py_UCS4 chr = unicode_next_codepoint(seq, &it->it_offset);
        it->it_index++;
        return unicode_char(chr);
    }

    it->it_seq = NULL;
    Py_DECREF(seq);
    return NULL;
}

static PyObject *
unicode_ascii_iter_next(PyObject *op)
{
    unicodeiterobject *it = (unicodeiterobject *)op;
    assert(it != NULL);
    PyObject *seq = it->it_seq;
    if (seq == NULL) {
        return NULL;
    }
    assert(_PyUnicode_CHECK(seq));
    assert(PyUnicode_IS_COMPACT_ASCII(seq));
    if (it->it_index < PyUnicode_GET_LENGTH(seq)) {
        const void *data = ((void*)(_PyASCIIObject_CAST(seq) + 1));
        Py_UCS1 chr = (Py_UCS1)PyUnicode_READ(PyUnicode_1BYTE_KIND,
                                              data, it->it_index);
        it->it_index++;
        return (PyObject*)&_Py_SINGLETON(strings).ascii[chr];
    }
    it->it_seq = NULL;
    Py_DECREF(seq);
    return NULL;
}

static PyObject *
unicodeiter_len(PyObject *op, PyObject *Py_UNUSED(ignored))
{
    unicodeiterobject *it = (unicodeiterobject *)op;
    Py_ssize_t len = 0;
    if (it->it_seq)
        len = PyUnicode_GET_LENGTH(it->it_seq) - it->it_index;
    return PyLong_FromSsize_t(len);
}

PyDoc_STRVAR(length_hint_doc, "Private method returning an estimate of len(list(it)).");

static PyObject *
unicodeiter_reduce(PyObject *op, PyObject *Py_UNUSED(ignored))
{
    unicodeiterobject *it = (unicodeiterobject *)op;
    PyObject *iter = _PyEval_GetBuiltin(&_Py_ID(iter));

    /* _PyEval_GetBuiltin can invoke arbitrary code,
     * call must be before access of iterator pointers.
     * see issue #101765 */

    if (it->it_seq != NULL) {
        return Py_BuildValue("N(O)n", iter, it->it_seq, it->it_index);
    } else {
        PyObject *u = _PyUnicode_GetEmpty();
        if (u == NULL) {
            Py_XDECREF(iter);
            return NULL;
        }
        return Py_BuildValue("N(N)", iter, u);
    }
}

PyDoc_STRVAR(reduce_doc, "Return state information for pickling.");

static PyObject *
unicodeiter_setstate(PyObject *op, PyObject *state)
{
    unicodeiterobject *it = (unicodeiterobject *)op;
    Py_ssize_t index = PyLong_AsSsize_t(state);
    if (index == -1 && PyErr_Occurred())
        return NULL;
    if (it->it_seq != NULL) {
        if (index < 0)
            index = 0;
        else if (index > PyUnicode_GET_LENGTH(it->it_seq))
            index = PyUnicode_GET_LENGTH(it->it_seq); /* iterator truncated */
        it->it_index = index;
        /* The cursor of a FSR string is the index itself. */
        it->it_offset = index;
        if (_PyASCIIObject_CAST(it->it_seq)->state.utf8_storage) {
            it->it_offset = unicode_utf8_offset(it->it_seq, index);
        }
    }
    Py_RETURN_NONE;
}

PyDoc_STRVAR(setstate_doc, "Set state information for unpickling.");

static PyMethodDef unicodeiter_methods[] = {
    {"__length_hint__", unicodeiter_len, METH_NOARGS, length_hint_doc},
    {"__reduce__",      unicodeiter_reduce, METH_NOARGS, reduce_doc},
    {"__setstate__",    unicodeiter_setstate, METH_O, setstate_doc},
    {NULL,      NULL}       /* sentinel */
};

PyTypeObject PyUnicodeIter_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "str_iterator",         /* tp_name */
    sizeof(unicodeiterobject),      /* tp_basicsize */
    0,                  /* tp_itemsize */
    /* methods */
    unicodeiter_dealloc,/* tp_dealloc */
    0,                  /* tp_vectorcall_offset */
    0,                  /* tp_getattr */
    0,                  /* tp_setattr */
    0,                  /* tp_as_async */
    0,                  /* tp_repr */
    0,                  /* tp_as_number */
    0,                  /* tp_as_sequence */
    0,                  /* tp_as_mapping */
    0,                  /* tp_hash */
    0,                  /* tp_call */
    0,                  /* tp_str */
    PyObject_GenericGetAttr,        /* tp_getattro */
    0,                  /* tp_setattro */
    0,                  /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,/* tp_flags */
    0,                  /* tp_doc */
    unicodeiter_traverse, /* tp_traverse */
    0,                  /* tp_clear */
    0,                  /* tp_richcompare */
    0,                  /* tp_weaklistoffset */
    PyObject_SelfIter,          /* tp_iter */
    unicodeiter_next,   /* tp_iternext */
    unicodeiter_methods,            /* tp_methods */
    0,
};

PyTypeObject _PyUnicodeASCIIIter_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    .tp_name = "str_ascii_iterator",
    .tp_basicsize = sizeof(unicodeiterobject),
    .tp_dealloc = unicodeiter_dealloc,
    .tp_getattro = PyObject_GenericGetAttr,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = unicodeiter_traverse,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = unicode_ascii_iter_next,
    .tp_methods = unicodeiter_methods,
};

static PyObject *
unicode_iter(PyObject *seq)
{
    unicodeiterobject *it;

    if (!PyUnicode_Check(seq)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    if (PyUnicode_IS_COMPACT_ASCII(seq)) {
        it = PyObject_GC_New(unicodeiterobject, &_PyUnicodeASCIIIter_Type);
    }
    else {
        it = PyObject_GC_New(unicodeiterobject, &PyUnicodeIter_Type);
    }
    if (it == NULL)
        return NULL;
    it->it_index = 0;
    it->it_offset = 0;
    it->it_seq = Py_NewRef(seq);
    _PyObject_GC_TRACK(it);
    return (PyObject *)it;
}

static int
encode_wstr_utf8(wchar_t *wstr, char **str, const char *name)
{
    assert(str != NULL);

    size_t unused_output_length;
    int res = _Py_EncodeUTF8(wstr, str, &unused_output_length,
                             NULL, 1, _Py_ERROR_STRICT);
    if (res == -2) {
        PyErr_Format(PyExc_RuntimeError, "cannot encode %s", name);
        return -1;
    }
    if (res < 0) {
        PyErr_NoMemory();
        return -1;
    }
    return 0;
}


static int
config_get_codec_name(wchar_t **config_encoding)
{
    char *encoding;
    if (encode_wstr_utf8(*config_encoding, &encoding, "stdio_encoding") < 0) {
        return -1;
    }

    PyObject *name_obj = NULL;
    PyObject *codec = _PyCodec_Lookup(encoding);
    PyMem_RawFree(encoding);

    if (!codec)
        goto error;

    name_obj = PyObject_GetAttrString(codec, "name");
    Py_CLEAR(codec);
    if (!name_obj) {
        goto error;
    }

    wchar_t *wname = PyUnicode_AsWideCharString(name_obj, NULL);
    Py_DECREF(name_obj);
    if (wname == NULL) {
        goto error;
    }

    wchar_t *raw_wname = _PyMem_RawWcsdup(wname);
    if (raw_wname == NULL) {
        PyMem_Free(wname);
        PyErr_NoMemory();
        goto error;
    }

    PyMem_RawFree(*config_encoding);
    *config_encoding = raw_wname;

    PyMem_Free(wname);
    return 0;

error:
    Py_XDECREF(codec);
    Py_XDECREF(name_obj);
    return -1;
}


static PyStatus
init_stdio_encoding(PyInterpreterState *interp)
{
    /* Update the stdio encoding to the normalized Python codec name. */
    PyConfig *config = (PyConfig*)_PyInterpreterState_GetConfig(interp);
    if (config->stdio_encoding == NULL) {
        /* gh-86427: The encoding is determined for every stream. */
        return _PyStatus_OK();
    }
    if (config_get_codec_name(&config->stdio_encoding) < 0) {
        return _PyStatus_ERR("failed to get the Python codec name "
                             "of the stdio encoding");
    }
    return _PyStatus_OK();
}


static int
init_fs_codec(PyInterpreterState *interp)
{
    const PyConfig *config = _PyInterpreterState_GetConfig(interp);

    _Py_error_handler error_handler;
    error_handler = get_error_handler_wide(config->filesystem_errors);
    if (error_handler == _Py_ERROR_UNKNOWN) {
        PyErr_SetString(PyExc_RuntimeError, "unknown filesystem error handler");
        return -1;
    }

    char *encoding, *errors;
    if (encode_wstr_utf8(config->filesystem_encoding,
                         &encoding,
                         "filesystem_encoding") < 0) {
        return -1;
    }

    if (encode_wstr_utf8(config->filesystem_errors,
                         &errors,
                         "filesystem_errors") < 0) {
        PyMem_RawFree(encoding);
        return -1;
    }

    struct _Py_unicode_fs_codec *fs_codec = &interp->unicode.fs_codec;
    PyMem_RawFree(fs_codec->encoding);
    fs_codec->encoding = encoding;
    /* encoding has been normalized by init_fs_encoding() */
    fs_codec->utf8 = (strcmp(encoding, "utf-8") == 0);
    PyMem_RawFree(fs_codec->errors);
    fs_codec->errors = errors;
    fs_codec->error_handler = error_handler;

#ifdef _Py_FORCE_UTF8_FS_ENCODING
    assert(fs_codec->utf8 == 1);
#endif

    /* At this point, PyUnicode_EncodeFSDefault() and
       PyUnicode_DecodeFSDefault() can now use the Python codec rather than
       the C implementation of the filesystem encoding. */

    /* Set Py_FileSystemDefaultEncoding and Py_FileSystemDefaultEncodeErrors
       global configuration variables. */
    if (_Py_IsMainInterpreter(interp)) {

        if (_Py_SetFileSystemEncoding(fs_codec->encoding,
                                      fs_codec->errors) < 0) {
            PyErr_NoMemory();
            return -1;
        }
    }
    return 0;
}


static PyStatus
init_fs_encoding(PyThreadState *tstate)
{
    PyInterpreterState *interp = tstate->interp;

    /* Update the filesystem encoding to the normalized Python codec name.
       For example, replace "ANSI_X3.4-1968" (locale encoding) with "ascii"
       (Python codec name). */
    PyConfig *config = (PyConfig*)_PyInterpreterState_GetConfig(interp);
    if (config_get_codec_name(&config->filesystem_encoding) < 0) {
        _Py_DumpPathConfig(tstate);
        return _PyStatus_ERR("failed to get the Python codec "
                             "of the filesystem encoding");
    }

    if (init_fs_codec(interp) < 0) {
        return _PyStatus_ERR("cannot initialize filesystem codec");
    }
    return _PyStatus_OK();
}


PyStatus
_PyUnicode_InitEncodings(PyThreadState *tstate)
{
    PyStatus status = _PyCodec_InitRegistry(tstate->interp);
    if (_PyStatus_EXCEPTION(status)) {
        return status;
    }
    status = init_fs_encoding(tstate);
    if (_PyStatus_EXCEPTION(status)) {
        return status;
    }

    return init_stdio_encoding(tstate->interp);
}


static void
_PyUnicode_FiniEncodings(struct _Py_unicode_fs_codec *fs_codec)
{
    PyMem_RawFree(fs_codec->encoding);
    fs_codec->encoding = NULL;
    fs_codec->utf8 = 0;
    PyMem_RawFree(fs_codec->errors);
    fs_codec->errors = NULL;
    fs_codec->error_handler = _Py_ERROR_UNKNOWN;
}


#ifdef Py_DEBUG
static inline int
unicode_is_finalizing(void)
{
    return (get_interned_dict(_PyInterpreterState_Main()) == NULL);
}
#endif


void
_PyUnicode_FiniTypes(PyInterpreterState *interp)
{
    _PyStaticType_FiniBuiltin(interp, &EncodingMapType);
    _PyStaticType_FiniBuiltin(interp, &PyFieldNameIter_Type);
    _PyStaticType_FiniBuiltin(interp, &PyFormatterIter_Type);
}


void
_PyUnicode_Fini(PyInterpreterState *interp)
{
    struct _Py_unicode_state *state = &interp->unicode;

    if (!has_shared_intern_dict(interp)) {
        // _PyUnicode_ClearInterned() must be called before _PyUnicode_Fini()
        assert(get_interned_dict(interp) == NULL);
    }

    _PyUnicode_FiniEncodings(&state->fs_codec);

    // bpo-47182: force a unicodedata CAPI capsule re-import on
    // subsequent initialization of interpreter.
    interp->unicode.ucnhash_capi = NULL;

    unicode_clear_identifiers(state);
}

/* A _string module, to export formatter_parser and formatter_field_name_split
   to the string.Formatter class implemented in Python. */

static PyMethodDef _string_methods[] = {
    {"formatter_field_name_split", formatter_field_name_split,
     METH_O, PyDoc_STR("split the argument as a field name")},
    {"formatter_parser", formatter_parser,
     METH_O, PyDoc_STR("parse the argument as a format string")},
    {NULL, NULL}
};

static PyModuleDef_Slot module_slots[] = {
    _Py_ABI_SLOT,
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};

static struct PyModuleDef _string_module = {
    PyModuleDef_HEAD_INIT,
    .m_name = "_string",
    .m_doc = PyDoc_STR("string helper module"),
    .m_size = 0,
    .m_methods = _string_methods,
    .m_slots = module_slots,
};

PyMODINIT_FUNC
PyInit__string(void)
{
    return PyModuleDef_Init(&_string_module);
}


#undef PyUnicode_KIND
int PyUnicode_KIND(PyObject *op)
{
    if (!PyUnicode_Check(op)) {
        PyErr_Format(PyExc_TypeError, "expect str, got %T", op);
        return -1;
    }
    return _PyASCIIObject_CAST(op)->state.kind;
}

#undef PyUnicode_DATA
void* PyUnicode_DATA(PyObject *op)
{
    if (!PyUnicode_Check(op)) {
        PyErr_Format(PyExc_TypeError, "expect str, got %T", op);
        return NULL;
    }
    return _PyUnicode_DATA(op);
}
