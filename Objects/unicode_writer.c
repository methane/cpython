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
#include "pycore_bytesobject.h"   // _PyBytes_RepeatBuffer()
#include "pycore_freelist.h"      // _Py_FREELIST_FREE()
#include "pycore_long.h"          // _PyLong_FormatWriter()
#include "pycore_unicodeobject.h" // _PyUnicode_Result()


#ifdef MS_WINDOWS
   /* On Windows, overallocate by 50% is the best factor */
#  define OVERALLOCATE_FACTOR 2
#else
   /* On Linux, overallocate by 25% is the best factor */
#  define OVERALLOCATE_FACTOR 4
#endif


/* Compilation of templated routines */

#define STRINGLIB_GET_EMPTY() _PyUnicode_GetEmpty()

#include "stringlib/ucs1lib.h"
#include "stringlib/find_max_char.h"
#include "stringlib/undef.h"


/* Reserve bytes, keeping one extra byte as an overflow sentinel. */
int
_PyUnicodeWriter_PrepareUTF8(_PyUnicodeWriter *writer, Py_ssize_t size)
{
    assert(size >= 0);
    _PyUnicodeUTF8View view = {0};
    Py_ssize_t used = writer->utf8_pos;
    if (writer->readonly != NULL) {
        if (_PyUnicodeUTF8View_Init(&view, writer->readonly) < 0) {
            return -1;
        }
        if (used < 0) {
            used = view.size;
            if (writer->pos != PyUnicode_GET_LENGTH(writer->readonly)) {
                used = 0;
                for (Py_ssize_t i = 0; i < writer->pos; i++) {
                    unsigned char lead = (unsigned char)view.data[used];
                    used += lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
                }
            }
        }
    }
    if (size > PY_SSIZE_T_MAX - used - 1) {
        goto nomemory;
    }
    Py_ssize_t needed = used + size;
    if (needed <= writer->utf8_size && writer->readonly == NULL) {
        return 0;
    }
    needed = Py_MAX(needed, writer->min_length);
    if (needed == PY_SSIZE_T_MAX) {
        goto nomemory;
    }
    if (writer->overallocate && writer->utf8 != NULL &&
        needed <= PY_SSIZE_T_MAX - 1 - needed / OVERALLOCATE_FACTOR) {
        needed += needed / OVERALLOCATE_FACTOR;
    }
    char *data = PyMem_Realloc(writer->utf8, needed + 1);
    if (data == NULL) {
        goto nomemory;
    }
    if (writer->readonly != NULL) {
        memcpy(data, view.data, used);
        Py_CLEAR(writer->readonly);
        _PyUnicodeUTF8View_Clear(&view);
    }
    writer->utf8 = data;
    writer->utf8_pos = used;
    writer->utf8_size = needed;
    data[needed] = 0;
    return 0;

nomemory:
    _PyUnicodeUTF8View_Clear(&view);
    PyErr_NoMemory();
    return -1;
}

int
_PyUnicodeWriter_WriteFill(_PyUnicodeWriter *writer, Py_UCS4 ch, Py_ssize_t count)
{
    assert(count >= 0);
    if (count == 0) {
        return 0;
    }
    unsigned char bytes[4];
    Py_ssize_t size = _PyUnicode_WriteUTF8Char(bytes, ch) - bytes;
    if (count > PY_SSIZE_T_MAX / size) {
        PyErr_NoMemory();
        return -1;
    }
    Py_ssize_t total = count * size;
    if (_PyUnicodeWriter_PrepareUTF8(writer, total) < 0) {
        return -1;
    }
    _PyBytes_RepeatBuffer(_PyUnicodeWriter_UTF8Data(writer), total,
                          (const char *)bytes, size);
    _PyUnicodeWriter_AdvanceUTF8(writer, total, count);
    return 0;
}

/* The caller supplies validated UTF-8/surrogatepass bytes and their length
   in code points. No public strict UTF-8 cache is populated. */
int
_PyUnicodeWriter_WriteUTF8(_PyUnicodeWriter *writer, const char *data,
                           Py_ssize_t size, Py_ssize_t length)
{
    assert(size >= length && length >= 0);
    if (length > PY_SSIZE_T_MAX - writer->pos ||
        _PyUnicodeWriter_PrepareUTF8(writer, size) < 0) {
        if (!PyErr_Occurred()) {
            PyErr_NoMemory();
        }
        return -1;
    }
    if (size != 0) {
        memcpy(writer->utf8 + writer->utf8_pos, data, size);
    }
    _PyUnicodeWriter_AdvanceUTF8(writer, size, length);
    return 0;
}

void
_PyUnicodeWriter_Truncate(_PyUnicodeWriter *writer, Py_ssize_t pos)
{
    assert(0 <= pos && pos <= writer->pos);
    const char *data = writer->utf8;
    if (writer->readonly != NULL) {
        if (pos != writer->pos) {
            writer->pos = pos;
            writer->utf8_pos = -1;
        }
        return;
    }
    while (writer->pos > pos) {
        do {
            writer->utf8_pos--;
        } while ((data[writer->utf8_pos] & 0xc0) == 0x80);
        writer->pos--;
    }
}

void
_PyUnicodeWriter_Init(_PyUnicodeWriter *writer)
{
    memset(writer, 0, sizeof(*writer));
}


PyUnicodeWriter*
PyUnicodeWriter_Create(Py_ssize_t length)
{
    if (length < 0) {
        PyErr_SetString(PyExc_ValueError,
                        "length must be positive");
        return NULL;
    }

    const size_t size = sizeof(_PyUnicodeWriter);
    PyUnicodeWriter *pub_writer;
    pub_writer = _Py_FREELIST_POP_MEM(unicode_writers);
    if (pub_writer == NULL) {
        pub_writer = (PyUnicodeWriter *)PyMem_Malloc(size);
        if (pub_writer == NULL) {
            return (PyUnicodeWriter *)PyErr_NoMemory();
        }
    }
    _PyUnicodeWriter *writer = (_PyUnicodeWriter *)pub_writer;

    _PyUnicodeWriter_Init(writer);
    // The buffer is created lazily at the first write, except if
    // the read-only optimization is used.
    writer->min_length = length;
    writer->overallocate = 1;

    return pub_writer;
}


void
PyUnicodeWriter_Discard(PyUnicodeWriter *writer)
{
    if (writer == NULL) {
        return;
    }
    _PyUnicodeWriter_Dealloc((_PyUnicodeWriter*)writer);
    _Py_FREELIST_FREE(unicode_writers, writer, PyMem_Free);
}


int
_PyUnicodeWriter_WriteChar(_PyUnicodeWriter *writer, Py_UCS4 ch)
{
    if (ch < 256 && writer->pos == 0 && writer->utf8 == NULL) {
        PyObject *str = PyUnicode_FromOrdinal(ch);
        if (str == NULL) {
            return -1;
        }
        int res = _PyUnicodeWriter_WriteStr(writer, str);
        Py_DECREF(str);
        return res;
    }
    if (writer->readonly == NULL && writer->utf8_size - writer->utf8_pos >= 4) {
        unsigned char *out = (unsigned char *)writer->utf8 + writer->utf8_pos;
        writer->utf8_pos = (char *)_PyUnicode_WriteUTF8Char(out, ch) - writer->utf8;
        writer->pos++;
        return 0;
    }
    unsigned char bytes[4];
    Py_ssize_t size = _PyUnicode_WriteUTF8Char(bytes, ch) - bytes;
    /* The callers reserve code points, not bytes: a buffer that is too small
       for one more character is overallocated, so that it does not grow
       again for each of the next characters. */
    unsigned char overallocate = writer->overallocate;
    writer->overallocate = 1;
    int res = _PyUnicodeWriter_WriteUTF8(writer, (const char *)bytes, size, 1);
    writer->overallocate = overallocate;
    return res;
}


int
PyUnicodeWriter_WriteChar(PyUnicodeWriter *writer, Py_UCS4 ch)
{
    if (ch > _Py_MAX_UNICODE) {
        PyErr_SetString(PyExc_ValueError,
                        "character must be in range(0x110000)");
        return -1;
    }

    return _PyUnicodeWriter_WriteChar((_PyUnicodeWriter*)writer, ch);
}


int
_PyUnicodeWriter_WriteStr(_PyUnicodeWriter *writer, PyObject *str)
{
    assert(PyUnicode_Check(str));

    Py_ssize_t len = PyUnicode_GET_LENGTH(str);
    if (len == 0) {
        return 0;
    }
    if (writer->pos == 0 && writer->utf8 == NULL &&
        PyUnicode_CheckExact(str)) {
        Py_ssize_t size = -1;
        (void)_PyUnicode_GetPrimaryUTF8(str, &size);
        /* Preserve identity when the entire result is one existing string. */
        Py_XSETREF(writer->readonly, Py_NewRef(str));
        writer->pos = len;
        writer->utf8_pos = size;
        return 0;
    }
    _PyUnicodeUTF8View view;
    if (_PyUnicodeUTF8View_Init(&view, str) < 0) {
        return -1;
    }
    int res = _PyUnicodeWriter_WriteUTF8(writer, view.data, view.size, len);
    _PyUnicodeUTF8View_Clear(&view);
    return res;
}


int
PyUnicodeWriter_WriteStr(PyUnicodeWriter *pub_writer, PyObject *obj)
{
    _PyUnicodeWriter *writer = (_PyUnicodeWriter*)pub_writer;
    PyTypeObject *type = Py_TYPE(obj);
    if (type == &PyUnicode_Type) {
        return _PyUnicodeWriter_WriteStr(writer, obj);
    }

    if (type == &PyLong_Type) {
        return _PyLong_FormatWriter(writer, obj, 10, 0);
    }

    PyObject *str = PyObject_Str(obj);
    if (str == NULL) {
        return -1;
    }

    int res = _PyUnicodeWriter_WriteStr(writer, str);
    Py_DECREF(str);
    return res;
}


int
PyUnicodeWriter_WriteRepr(PyUnicodeWriter *pub_writer, PyObject *obj)
{
    _PyUnicodeWriter *writer = (_PyUnicodeWriter*)pub_writer;
    if (obj == NULL) {
        return _PyUnicodeWriter_WriteASCIIString(writer, "<NULL>", 6);
    }

    if (Py_TYPE(obj) == &PyLong_Type) {
        return _PyLong_FormatWriter(writer, obj, 10, 0);
    }
    // Fast path for None; see gh-159813 for the rationale.
    if (obj == Py_None) {
        return _PyUnicodeWriter_WriteASCIIString(writer, "None", 4);
    }

    PyObject *repr = PyObject_Repr(obj);
    if (repr == NULL) {
        return -1;
    }

    int res = _PyUnicodeWriter_WriteStr(writer, repr);
    Py_DECREF(repr);
    return res;
}


int
_PyUnicodeWriter_WriteSubstring(_PyUnicodeWriter *writer, PyObject *str,
                                Py_ssize_t start, Py_ssize_t end)
{
    assert(0 <= start);
    assert(start <= end);
    assert(end <= PyUnicode_GET_LENGTH(str));

    if (start == 0 && end == PyUnicode_GET_LENGTH(str)) {
        return _PyUnicodeWriter_WriteStr(writer, str);
    }

    Py_ssize_t len = end - start;
    if (len == 0) {
        return 0;
    }

    const char *data = _PyUnicode_GetPrimaryUTF8(str, NULL);
    if (data == NULL) {
        /* FSR-primary string */
        PyObject *sub = PyUnicode_Substring(str, start, end);
        if (sub == NULL) {
            return -1;
        }
        int res = _PyUnicodeWriter_WriteStr(writer, sub);
        Py_DECREF(sub);
        return res;
    }
    Py_ssize_t begin = _PyUnicode_UTF8OffsetFromIndex(str, start);
    Py_ssize_t stop = _PyUnicode_UTF8OffsetFromIndex(str, end);
    return _PyUnicodeWriter_WriteUTF8(writer, data + begin, stop - begin, len);
}


int
PyUnicodeWriter_WriteSubstring(PyUnicodeWriter *writer, PyObject *str,
                               Py_ssize_t start, Py_ssize_t end)
{
    if (!PyUnicode_Check(str)) {
        PyErr_Format(PyExc_TypeError, "expect str, not %T", str);
        return -1;
    }
    if (start < 0 || start > end) {
        PyErr_Format(PyExc_ValueError, "invalid start argument");
        return -1;
    }
    if (end > PyUnicode_GET_LENGTH(str)) {
        PyErr_Format(PyExc_ValueError, "invalid end argument");
        return -1;
    }

    return _PyUnicodeWriter_WriteSubstring((_PyUnicodeWriter*)writer, str,
                                           start, end);
}


int
_PyUnicodeWriter_WriteASCIIString(_PyUnicodeWriter *writer,
                                  const char *ascii, Py_ssize_t len)
{
    if (len == -1)
        len = strlen(ascii);

    if (len == 0) {
        return 0;
    }

    assert(ucs1lib_find_max_char((const Py_UCS1*)ascii, (const Py_UCS1*)ascii + len) <= 127);

    return _PyUnicodeWriter_WriteUTF8(writer, ascii, len, len);
}


int
PyUnicodeWriter_WriteASCII(PyUnicodeWriter *writer,
                           const char *str,
                           Py_ssize_t size)
{
    assert(writer != NULL);
    _Py_AssertHoldsTstate();

    return _PyUnicodeWriter_WriteASCIIString((_PyUnicodeWriter*)writer, str, size);
}


int
PyUnicodeWriter_WriteUTF8(PyUnicodeWriter *writer,
                          const char *str,
                          Py_ssize_t size)
{
    if (size < 0) {
        size = strlen(str);
    }

    return _PyUnicode_DecodeUTF8Writer((_PyUnicodeWriter*)writer, str, size,
                                       _Py_ERROR_STRICT, NULL, NULL);
}


int
PyUnicodeWriter_DecodeUTF8Stateful(PyUnicodeWriter *writer,
                                   const char *str,
                                   Py_ssize_t size,
                                   const char *errors,
                                   Py_ssize_t *consumed)
{
    if (size < 0) {
        size = strlen(str);
    }

    return _PyUnicode_DecodeUTF8Writer((_PyUnicodeWriter*)writer, str, size,
                                       _Py_ERROR_UNKNOWN, errors,
                                       consumed);
}


int
_PyUnicodeWriter_WriteLatin1String(_PyUnicodeWriter *writer,
                                   const char *str, Py_ssize_t len)
{
    if (len == 0) {
        return 0;
    }

    if (len > PY_SSIZE_T_MAX / 2) {
        PyErr_NoMemory();
        return -1;
    }
    if (_PyUnicodeWriter_PrepareUTF8(writer, len * 2) < 0)
        return -1;
    unsigned char *start = (unsigned char *)_PyUnicodeWriter_UTF8Data(writer);
    unsigned char *out = start;
    for (Py_ssize_t i = 0; i < len; i++)
        out = _PyUnicode_WriteUTF8Char(out, (unsigned char)str[i]);
    _PyUnicodeWriter_AdvanceUTF8(writer, out - start, len);
    return 0;
}


PyObject *
_PyUnicodeWriter_Finish(_PyUnicodeWriter *writer)
{
    PyObject *str;
    if (writer->readonly != NULL) {
        str = writer->readonly;
        writer->readonly = NULL;
        if (writer->pos != PyUnicode_GET_LENGTH(str)) {
            PyObject *part = PyUnicode_Substring(str, 0, writer->pos);
            Py_DECREF(str);
            str = part;
        }
        else {
            str = _PyUnicode_Result(str);
        }
    }
    else {
#ifdef Py_DEBUG
        if (writer->utf8 != NULL && writer->utf8[writer->utf8_size] != 0) {
            _Py_FatalErrorFormat(__func__,
                "Buffer overflow detected in PyUnicodeWriter %p at position %zd",
                writer, writer->utf8_size);
        }
#endif
        str = _PyUnicode_FromValidatedUTF8(writer->utf8 ? writer->utf8 : "",
                                          writer->utf8_pos, writer->pos);
        assert(str == NULL || PyUnicode_GET_LENGTH(str) == writer->pos);
    }
    PyMem_Free(writer->utf8);
    writer->utf8 = NULL;
    writer->utf8_pos = writer->utf8_size = writer->pos = 0;
    return str;
}


PyObject *
_PyUnicodeWriter_FinishWithSize(_PyUnicodeWriter *writer, Py_ssize_t size)
{
    assert(0 <= size && size <= writer->pos);
    _PyUnicodeWriter_Truncate(writer, size);
    return _PyUnicodeWriter_Finish(writer);
}


PyObject*
PyUnicodeWriter_Finish(PyUnicodeWriter *writer)
{
    PyObject *str = _PyUnicodeWriter_Finish((_PyUnicodeWriter*)writer);
    assert(((_PyUnicodeWriter*)writer)->readonly == NULL);
    _Py_FREELIST_FREE(unicode_writers, writer, PyMem_Free);
    return str;
}


void
_PyUnicodeWriter_Dealloc(_PyUnicodeWriter *writer)
{
    Py_CLEAR(writer->readonly);
    PyMem_Free(writer->utf8);
    writer->utf8 = NULL;
}
