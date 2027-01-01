#ifndef Py_INTERNAL_UNICODEOBJECT_H
#define Py_INTERNAL_UNICODEOBJECT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_fileutils.h"     // _Py_error_handler
#include "pycore_ucnhash.h"       // _PyUnicode_Name_CAPI
#include "pycore_runtime.h"       // _Py_LATIN1_CHR()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_PTR_ACQUIRE


// Maximum code point of Unicode 6.0: 0x10ffff (1,114,111).
#define _Py_MAX_UNICODE 0x10ffff


extern int _PyUnicode_IsModifiable(PyObject *unicode);
extern PyObject* _PyUnicode_Result(PyObject *unicode);
extern int _PyUnicode_DecodeUTF8Writer(
    _PyUnicodeWriter *writer,
    const char *s,
    Py_ssize_t size,
    _Py_error_handler error_handler,
    const char *errors,
    Py_ssize_t *consumed);
extern PyObject* _PyUnicode_GetEmpty(void);
PyAPI_FUNC(PyObject*) _PyUnicode_BinarySlice(PyObject *, PyObject *, PyObject *);
PyAPI_FUNC(PyObject *) _PyUnicode_Repeat(PyObject *str, Py_ssize_t len);


/* Generic helper macro to convert characters of different types.
   from_type and to_type have to be valid type names, begin and end
   are pointers to the source characters which should be of type
   "from_type *".  to is a pointer of type "to_type *" and points to the
   buffer where the result characters are written to. */
#define _PyUnicode_CONVERT_BYTES(from_type, to_type, begin, end, to) \
    do {                                                \
        to_type *_to = (to_type *)(to);                 \
        const from_type *_iter = (const from_type *)(begin);\
        const from_type *_end = (const from_type *)(end);\
        Py_ssize_t n = (_end) - (_iter);                \
        const from_type *_unrolled_end =                \
            _iter + _Py_SIZE_ROUND_DOWN(n, 4);          \
        while (_iter < (_unrolled_end)) {               \
            _to[0] = (to_type) _iter[0];                \
            _to[1] = (to_type) _iter[1];                \
            _to[2] = (to_type) _iter[2];                \
            _to[3] = (to_type) _iter[3];                \
            _iter += 4; _to += 4;                       \
        }                                               \
        while (_iter < (_end))                          \
            *_to++ = (to_type) *_iter++;                \
    } while (0)


static inline void
_PyUnicode_Fill(int kind, void *data, Py_UCS4 value,
                Py_ssize_t start, Py_ssize_t length)
{
    assert(0 <= start);
    switch (kind) {
    case PyUnicode_1BYTE_KIND: {
        assert(value <= 0xff);
        Py_UCS1 ch = (unsigned char)value;
        Py_UCS1 *to = (Py_UCS1 *)data + start;
        memset(to, ch, length);
        break;
    }
    case PyUnicode_2BYTE_KIND: {
        assert(value <= 0xffff);
        Py_UCS2 ch = (Py_UCS2)value;
        Py_UCS2 *to = (Py_UCS2 *)data + start;
        const Py_UCS2 *end = to + length;
        for (; to < end; ++to) *to = ch;
        break;
    }
    case PyUnicode_4BYTE_KIND: {
        assert(value <= _Py_MAX_UNICODE);
        Py_UCS4 ch = value;
        Py_UCS4 * to = (Py_UCS4 *)data + start;
        const Py_UCS4 *end = to + length;
        for (; to < end; ++to) *to = ch;
        break;
    }
    default: Py_UNREACHABLE();
    }
}

static inline int
_PyUnicode_EnsureUnicode(PyObject *obj)
{
    if (!PyUnicode_Check(obj)) {
        PyErr_Format(PyExc_TypeError,
                     "must be str, not %T", obj);
        return -1;
    }
    return 0;
}

static inline char*
_PyUnicode_UTF8(PyObject *op)
{
    return FT_ATOMIC_LOAD_PTR_ACQUIRE(_PyCompactUnicodeObject_CAST(op)->utf8);
}

/* true if the Unicode object has an allocated UTF-8 memory block
   (not shared with other data) */
static inline int _PyUnicode_HAS_UTF8_MEMORY(PyObject *op)
{
    return (!PyUnicode_IS_COMPACT_ASCII(op)
            && !_PyASCIIObject_CAST(op)->state.utf8_storage
            && _PyUnicode_UTF8(op) != NULL
            && _PyUnicode_UTF8(op) != PyUnicode_DATA(op));
}

/* Internal UTF-8/surrogatepass storage and append operations.
   GetPrimaryUTF8 accepts a NULL size pointer when the length is not needed. */
PyAPI_FUNC(const char *) _PyUnicode_GetPrimaryUTF8(PyObject *, Py_ssize_t *);
/* Return the UTF-8/surrogatepass data of any string.  It is valid as long as
   the string.  An FSR-primary string is encoded once, and the result is
   cached.  Return NULL with an exception set on error. */
extern const char *_PyUnicode_AsSurrogatepassUTF8(PyObject *, Py_ssize_t *);
/* Conversions between code point indexes and byte offsets of a string for
   which _PyUnicode_AsSurrogatepassUTF8() succeeded.  They use the position
   index of the string, never the FSR, and cannot fail.  Byte offsets must be
   code point boundaries.
   Export for '_testinternalcapi' shared extension. */
PyAPI_FUNC(Py_ssize_t) _PyUnicode_UTF8OffsetFromIndex(PyObject *str,
                                                      Py_ssize_t index);
PyAPI_FUNC(Py_ssize_t) _PyUnicode_UTF8IndexFromOffset(PyObject *str,
                                                      Py_ssize_t offset);
/* Return str[start:end], with start and end given as byte offsets. */
PyAPI_FUNC(PyObject *) _PyUnicode_UTF8Slice(PyObject *str, Py_ssize_t start,
                                            Py_ssize_t end);
/* Return a pointer to the first (direction > 0) or last occurrence of the
   UTF-8 encoded character x[0:m] in the UTF-8 data s[0:n], or NULL. */
extern const char *_PyUnicode_UTF8FindChar(
    const char *s, Py_ssize_t n, const char *x, Py_ssize_t m, int direction);
PyAPI_FUNC(int) _PyUnicodeWriter_WriteUTF8(_PyUnicodeWriter *, const char *,
                                      Py_ssize_t, Py_ssize_t);
/* Input is validated UTF-8/surrogatepass, with its code point count. */
extern PyObject *_PyUnicode_FromValidatedUTF8(const char *, Py_ssize_t, Py_ssize_t);
extern void _PyUnicodeWriter_Truncate(_PyUnicodeWriter *, Py_ssize_t);

/* Reserve bytes for direct UTF-8 writes. The UTF8Data() write pointer remains
   valid until the next prepare/append call. Advance commits complete code
   points; for ASCII, size and length are equal. */
PyAPI_FUNC(int) _PyUnicodeWriter_PrepareUTF8(_PyUnicodeWriter *, Py_ssize_t);
extern int _PyUnicodeWriter_WriteFill(_PyUnicodeWriter *, Py_UCS4, Py_ssize_t);

static inline char *
_PyUnicodeWriter_UTF8Data(_PyUnicodeWriter *writer)
{
    assert(writer->readonly == NULL);
    return writer->utf8 == NULL ? NULL : writer->utf8 + writer->utf8_pos;
}

static inline void
_PyUnicodeWriter_AdvanceUTF8(_PyUnicodeWriter *writer,
                            Py_ssize_t size, Py_ssize_t length)
{
    assert(writer->readonly == NULL);
    assert(size >= length && length >= 0);
    assert(size <= writer->utf8_size - writer->utf8_pos);
    assert(length <= PY_SSIZE_T_MAX - writer->pos);
    writer->utf8_pos += size;
    writer->pos += length;
}

static inline unsigned char *
_PyUnicode_WriteUTF8Char(unsigned char *p, Py_UCS4 ch)
{
    if (ch < 0x80) {
        *p++ = ch;
    }
    else if (ch < 0x800) {
        *p++ = 0xc0 | (ch >> 6);
        *p++ = 0x80 | (ch & 63);
    }
    else if (ch < 0x10000) {
        *p++ = 0xe0 | (ch >> 12);
        *p++ = 0x80 | ((ch >> 6) & 63);
        *p++ = 0x80 | (ch & 63);
    }
    else {
        *p++ = 0xf0 | (ch >> 18);
        *p++ = 0x80 | ((ch >> 12) & 63);
        *p++ = 0x80 | ((ch >> 6) & 63);
        *p++ = 0x80 | (ch & 63);
    }
    return p;
}

/* Decode one code point of validated UTF-8/surrogatepass data. */
static inline Py_UCS4
_PyUnicode_ReadUTF8Char(const unsigned char **ptr)
{
    const unsigned char *p = *ptr;
    Py_UCS4 ch = *p++;
    if (ch >= 0xf0) {
        ch = ((ch & 7) << 18) | ((p[0] & 63) << 12) |
             ((p[1] & 63) << 6) | (p[2] & 63);
        p += 3;
    }
    else if (ch >= 0xe0) {
        ch = ((ch & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63);
        p += 2;
    }
    else if (ch >= 0xc0) {
        ch = ((ch & 31) << 6) | (*p++ & 63);
    }
    *ptr = p;
    return ch;
}

/* _PyUnicode_Next() for loops: it reads the UTF-8 storage of compact strings
   without a function call. */
static inline int
_PyUnicode_NextInline(PyObject *str, Py_ssize_t *position, Py_UCS4 *ch)
{
    const PyASCIIObject *ascii = _PyASCIIObject_CAST(str);
    const unsigned char *data;
    Py_ssize_t size;
    if (PyUnicode_IS_COMPACT_ASCII(str)) {
        data = (const unsigned char *)(ascii + 1);
        size = ascii->length;
    }
    else if (ascii->state.compact && ascii->state.utf8_storage) {
        const PyCompactUnicodeObject *u = _PyCompactUnicodeObject_CAST(str);
        data = (const unsigned char *)(u + 1);
        size = u->utf8_length;
    }
    else {
        return _PyUnicode_Next(str, position, ch);
    }
    if (*position == size) {
        return 0;
    }
    const unsigned char *p = data + *position;
    *ch = _PyUnicode_ReadUTF8Char(&p);
    *position = p - data;
    return 1;
}

static inline int
_PyUnicodeWriter_WriteCharInline(_PyUnicodeWriter *writer, Py_UCS4 ch)
{
    assert(ch <= _Py_MAX_UNICODE);
    if (writer->readonly == NULL && writer->utf8_size - writer->utf8_pos >= 4) {
        unsigned char *out = (unsigned char *)writer->utf8 + writer->utf8_pos;
        writer->utf8_pos = (char *)_PyUnicode_WriteUTF8Char(out, ch) - writer->utf8;
        writer->pos++;
        return 0;
    }
    return _PyUnicodeWriter_WriteChar(writer, ch);
}

// Export for '_testcapi' shared extension
PyAPI_FUNC(PyObject*) _PyUnicodeWriter_FinishWithSize(
    _PyUnicodeWriter *writer,
    Py_ssize_t size);

/* --- Unicode API -------------------------------------------------------- */

// Export for '_json' shared extension
PyAPI_FUNC(int) _PyUnicode_CheckConsistency(
    PyObject *op,
    int check_content);

PyAPI_FUNC(void) _PyUnicode_ExactDealloc(PyObject *op);
extern Py_ssize_t _PyUnicode_InternedSize(void);
extern Py_ssize_t _PyUnicode_InternedSize_Immortal(void);

// Get a copy of a Unicode string.
// Export for '_datetime' shared extension.
PyAPI_FUNC(PyObject*) _PyUnicode_Copy(
    PyObject *unicode);

/* Create a new string from a buffer of ASCII characters.
   WARNING: Don't check if the string contains any non-ASCII character. */
extern PyObject* _PyUnicode_FromASCII(
    const char *buffer,
    Py_ssize_t size);

/* Maximum number of characters required for output of %jo or %jd or %p.
   We need at most ceil(log8(256)*sizeof(intmax_t)) digits,
   plus 1 for the sign, plus 2 for the 0x prefix (for %p),
   plus 1 for the terminal NUL. */
#define _Py_MAX_INTMAX_CHARS (5 + (sizeof(intmax_t)*8-1) / 3)

/* --- _PyUnicodeWriter API ----------------------------------------------- */

/* Format the object based on the format_spec, as defined in PEP 3101
   (Advanced String Formatting). */
extern int _PyUnicode_FormatAdvancedWriter(
    _PyUnicodeWriter *writer,
    PyObject *obj,
    PyObject *format_spec,
    Py_ssize_t start,
    Py_ssize_t end);

/* PyUnicodeWriter_Format, with va_list instead of `...` */
extern int _PyUnicodeWriter_FormatV(
    PyUnicodeWriter *writer,
    const char *format,
    va_list vargs);

/* --- iconv Codec -------------------------------------------------------- */

#ifdef _Py_HAVE_ICONV
extern PyObject* _PyUnicode_DecodeIconv(
    const char *encoding,       /* iconv encoding name */
    const char *string,         /* encoded string */
    Py_ssize_t length,          /* size of string */
    const char *errors,         /* error handling */
    Py_ssize_t *consumed);      /* bytes consumed, or NULL for non-stateful */

extern PyObject* _PyUnicode_EncodeIconv(
    const char *encoding,       /* iconv encoding name */
    PyObject *unicode,          /* Unicode object */
    const char *errors);        /* error handling */
#endif

/* --- UTF-7 Codecs ------------------------------------------------------- */

extern PyObject* _PyUnicode_EncodeUTF7(
    PyObject *unicode,          /* Unicode object */
    const char *errors);        /* error handling */

/* --- UTF-8 Codecs ------------------------------------------------------- */

// Export for '_tkinter' shared extension.
PyAPI_FUNC(PyObject*) _PyUnicode_AsUTF8String(
    PyObject *unicode,
    const char *errors);

/* --- UTF-32 Codecs ------------------------------------------------------ */

// Export for '_tkinter' shared extension
PyAPI_FUNC(PyObject*) _PyUnicode_EncodeUTF32(
    PyObject *object,           /* Unicode object */
    const char *errors,         /* error handling */
    int byteorder);             /* byteorder to use 0=BOM+native;-1=LE,1=BE */

/* --- UTF-16 Codecs ------------------------------------------------------ */

// Returns a Python string object holding the UTF-16 encoded value of
// the Unicode data.
//
// If byteorder is not 0, output is written according to the following
// byte order:
//
// byteorder == -1: little endian
// byteorder == 0:  native byte order (writes a BOM mark)
// byteorder == 1:  big endian
//
// If byteorder is 0, the output string will always start with the
// Unicode BOM mark (U+FEFF). In the other two modes, no BOM mark is
// prepended.
//
// Export for '_tkinter' shared extension
PyAPI_FUNC(PyObject*) _PyUnicode_EncodeUTF16(
    PyObject* unicode,          /* Unicode object */
    const char *errors,         /* error handling */
    int byteorder);             /* byteorder to use 0=BOM+native;-1=LE,1=BE */

/* --- Unicode-Escape Codecs ---------------------------------------------- */

/* Variant of PyUnicode_DecodeUnicodeEscape that supports partial decoding. */
extern PyObject* _PyUnicode_DecodeUnicodeEscapeStateful(
    const char *string,     /* Unicode-Escape encoded string */
    Py_ssize_t length,      /* size of string */
    const char *errors,     /* error handling */
    Py_ssize_t *consumed);  /* bytes consumed */

// Helper for PyUnicode_DecodeUnicodeEscape that detects invalid escape
// chars.
// Export for test_peg_generator.
PyAPI_FUNC(PyObject*) _PyUnicode_DecodeUnicodeEscapeInternal2(
    const char *string,     /* Unicode-Escape encoded string */
    Py_ssize_t length,      /* size of string */
    const char *errors,     /* error handling */
    Py_ssize_t *consumed,   /* bytes consumed */
    int *first_invalid_escape_char, /* on return, if not -1, contain the first
                                       invalid escaped char (<= 0xff) or invalid
                                       octal escape (> 0xff) in string. */
    const char **first_invalid_escape_ptr); /* on return, if not NULL, may
                                        point to the first invalid escaped
                                        char in string.
                                        May be NULL if errors is not NULL. */

/* --- Raw-Unicode-Escape Codecs ---------------------------------------------- */

/* Variant of PyUnicode_DecodeRawUnicodeEscape that supports partial decoding. */
extern PyObject* _PyUnicode_DecodeRawUnicodeEscapeStateful(
    const char *string,     /* Unicode-Escape encoded string */
    Py_ssize_t length,      /* size of string */
    const char *errors,     /* error handling */
    Py_ssize_t *consumed);  /* bytes consumed */

/* --- Latin-1 Codecs ----------------------------------------------------- */

extern PyObject* _PyUnicode_AsLatin1String(
    PyObject* unicode,
    const char* errors);

/* --- ASCII Codecs ------------------------------------------------------- */

extern PyObject* _PyUnicode_AsASCIIString(
    PyObject* unicode,
    const char* errors);

/* --- Character Map Codecs ----------------------------------------------- */

/* Translate an Unicode object by applying a character mapping table to
   it and return the resulting Unicode object.

   The mapping table must map Unicode ordinal integers to Unicode strings,
   Unicode ordinal integers or None (causing deletion of the character).

   Mapping tables may be dictionaries or sequences. Unmapped character
   ordinals (ones which cause a LookupError) are left untouched and
   are copied as-is.
*/
extern PyObject* _PyUnicode_EncodeCharmap(
    PyObject *unicode,          /* Unicode object */
    PyObject *mapping,          /* encoding mapping */
    const char *errors);        /* error handling */

/* --- Decimal Encoder ---------------------------------------------------- */

// Converts a Unicode object holding a decimal value to an ASCII string
// for using in int, float and complex parsers.
// Transforms code points that have decimal digit property to the
// corresponding ASCII digit code points.  Transforms spaces to ASCII.
// Transforms code points starting from the first non-ASCII code point that
// is neither a decimal digit nor a space to the end into '?'.
//
// Export for '_testinternalcapi' shared extension.
PyAPI_FUNC(PyObject*) _PyUnicode_TransformDecimalAndSpaceToASCII(
    PyObject *unicode);         /* Unicode object */

/* --- Methods & Slots ---------------------------------------------------- */

PyAPI_FUNC(PyObject*) _PyUnicode_JoinArray(
    PyObject *separator,
    PyObject *const *items,
    Py_ssize_t seqlen
    );

// Test whether a unicode is equal to ASCII string.  Return 1 if true,
// 0 otherwise.  The right argument must be ASCII-encoded string.
// Any error occurs inside will be cleared before return.
// Export for '_ctypes' shared extension
PyAPI_FUNC(int) _PyUnicode_EqualToASCIIString(
    PyObject *left,
    const char *right           /* ASCII-encoded string */
    );

/* Externally visible for str.strip(unicode) */
extern PyObject* _PyUnicode_XStrip(
    PyObject *self,
    int striptype,
    PyObject *sepobj
    );


/* Dedent a string.
   Intended to dedent Python source. Unlike `textwrap.dedent`, this
   only supports spaces and tabs and doesn't normalize empty lines.
   Return a new reference on success, NULL with exception set on error.
   */
extern PyObject* _PyUnicode_Dedent(PyObject *unicode);

/* --- Misc functions ----------------------------------------------------- */

extern PyObject* _PyUnicode_FormatLong(PyObject *, int, int, int);

// Fast equality check when the inputs are known to be exact unicode types.
// Export for '_pickle' shared extension.
PyAPI_FUNC(int) _PyUnicode_Equal(PyObject *, PyObject *);

extern int _PyUnicode_WideCharString_Converter(PyObject *, void *);
extern int _PyUnicode_WideCharString_Opt_Converter(PyObject *, void *);

// Export for test_peg_generator
PyAPI_FUNC(Py_ssize_t) _PyUnicode_ScanIdentifier(PyObject *);

#ifdef Py_DEBUG
PyAPI_FUNC(void) _PyUnicode_Dump(PyObject *op);
#endif

/* --- Runtime lifecycle -------------------------------------------------- */

extern void _PyUnicode_InitState(PyInterpreterState *);
extern PyStatus _PyUnicode_InitGlobalObjects(PyInterpreterState *);
extern PyStatus _PyUnicode_InitTypes(PyInterpreterState *);
extern void _PyUnicode_Fini(PyInterpreterState *);
extern void _PyUnicode_FiniTypes(PyInterpreterState *);

extern PyTypeObject _PyUnicodeASCIIIter_Type;

/* --- Interning ---------------------------------------------------------- */

// All these are "ref-neutral", like the public PyUnicode_InternInPlace.

// Explicit interning routines:
PyAPI_FUNC(void) _PyUnicode_InternMortal(PyInterpreterState *interp, PyObject **);
PyAPI_FUNC(void) _PyUnicode_InternImmortal(PyInterpreterState *interp, PyObject **);
// Left here to help backporting:
PyAPI_FUNC(void) _PyUnicode_InternInPlace(PyInterpreterState *interp, PyObject **p);
// Only for singletons in the _PyRuntime struct:
extern void _PyUnicode_InternStatic(PyInterpreterState *interp, PyObject **);

/* --- Other API ---------------------------------------------------------- */

extern void _PyUnicode_ClearInterned(PyInterpreterState *interp);

// Like PyUnicode_AsUTF8(), but check for embedded null characters.
// Export for '_sqlite3' shared extension, and for Argument Clinic code.
PyAPI_FUNC(const char *) _PyUnicode_AsUTF8NoNUL(PyObject *);


#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_UNICODEOBJECT_H */
