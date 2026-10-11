/* Fast unicode equal function optimized for dictobject.c and setobject.c */

/* Return 1 if two unicode objects are equal, 0 if not.
 * unicode_eq() is called when the hash of two unicode objects is equal.
 */
Py_LOCAL_INLINE(int)
unicode_eq(PyObject *str1, PyObject *str2)
{
    if (_PyASCIIObject_CAST(str1)->state.utf8_storage ||
        _PyASCIIObject_CAST(str2)->state.utf8_storage) {
        return _PyUnicode_EqualUTF8(str1, str2);
    }
    Py_ssize_t len = PyUnicode_GET_LENGTH(str1);
    if (PyUnicode_GET_LENGTH(str2) != len) {
        return 0;
    }

    int kind = PyUnicode_KIND(str1);
    if (PyUnicode_KIND(str2) != kind) {
        return 0;
    }

    /* Neither string has UTF-8 storage: read the FSR without the
       out-of-line call of PyUnicode_DATA(). */
    const void *data1 = PyUnicode_IS_COMPACT(str1)
        ? _PyUnicode_COMPACT_DATA(str1) : _PyUnicode_NONCOMPACT_DATA(str1);
    const void *data2 = PyUnicode_IS_COMPACT(str2)
        ? _PyUnicode_COMPACT_DATA(str2) : _PyUnicode_NONCOMPACT_DATA(str2);
    return (memcmp(data1, data2, len * kind) == 0);
}
