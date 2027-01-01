/* Finding the optimal width of unicode characters in a buffer */

/* find_max_char will work for bytes objects as well. */

#define MAX_CHAR_ASCII 0x7f
#define MAX_CHAR_UCS1  0xff

/* Mask selecting the bits that are set in a C 'size_t' holding several
   characters when at least one of them is wider than ASCII. */
#if SIZEOF_SIZE_T == 8
#  define MASK_ASCII 0x8080808080808080ULL
#elif SIZEOF_SIZE_T == 4
#  define MASK_ASCII 0x80808080U
#else
#  error C 'size_t' size should be either 4 or 8!
#endif

/* OR all characters into a single size_t accumulator and test the high bits
   at the end, instead of comparing each character. The accumulation loop has
   no branches, so compilers vectorize it. The start is first read in pieces
   until the pointer is aligned, so the loops can use plain word loads on
   every platform. Every 16 words, check whether a non-ASCII character has
   been seen and exit early. */
Py_LOCAL_INLINE(Py_UCS4)
STRINGLIB(find_max_char)(const STRINGLIB_CHAR *begin, const STRINGLIB_CHAR *end)
{
    const unsigned char *p = (const unsigned char *)begin;
    const unsigned char *_end = (const unsigned char *)end;
    size_t value = 0;

    if (p + SIZEOF_SIZE_T <= _end) {
        if (!_Py_IS_ALIGNED(p, ALIGNOF_SIZE_T)) {
            if (!_Py_IS_ALIGNED(p, sizeof(uint16_t))) {
                value |= *p++;
            }
            if (!_Py_IS_ALIGNED(p, sizeof(uint32_t))) {
                value |= *(const uint16_t *)p;
                p += sizeof(uint16_t);
            }
#if SIZEOF_SIZE_T == 8
            if (!_Py_IS_ALIGNED(p, SIZEOF_SIZE_T)) {
                value |= *(const uint32_t *)p;
                p += sizeof(uint32_t);
            }
#endif
            if (value & MASK_ASCII) {
                return MAX_CHAR_UCS1;
            }
            assert(_Py_IS_ALIGNED(p, ALIGNOF_SIZE_T));
        }

        for (; p + SIZEOF_SIZE_T * 16 <= _end; p += SIZEOF_SIZE_T * 16) {
            /* Four independent accumulators so the loop does not serialize on
               one register when the compiler does not vectorize it. */
            size_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
            for (int i = 0; i < 16 * SIZEOF_SIZE_T; i += 4 * SIZEOF_SIZE_T) {
                const size_t *w = (const size_t *)(p + i);
                v0 |= w[0];
                v1 |= w[1];
                v2 |= w[2];
                v3 |= w[3];
            }
            size_t block = v0 | v1 | v2 | v3;
            if (block & MASK_ASCII) {
                return MAX_CHAR_UCS1;
            }
            value |= block;
        }

        for (; p + SIZEOF_SIZE_T <= _end; p += SIZEOF_SIZE_T) {
            value |= *(const size_t *)p;
        }
    }

    /* Fewer than SIZEOF_SIZE_T bytes are left. Read them as two overlapping
       pieces, one from each end. OR does not mind seeing a byte twice. */
    if (p < _end) {
        size_t n = (size_t)(_end - p);
        if (n >= 4) {
            uint32_t a, b;
            memcpy(&a, p, 4);
            memcpy(&b, _end - 4, 4);
            value |= a | b;
        }
        else if (n >= 2) {
            uint16_t a, b;
            memcpy(&a, p, 2);
            memcpy(&b, _end - 2, 2);
            value |= a | b;
        }
        else {
            value |= *p;
        }
    }

    if (value & MASK_ASCII) {
        return MAX_CHAR_UCS1;
    }
    return MAX_CHAR_ASCII;
}

#undef MASK_ASCII
#undef MAX_CHAR_ASCII
#undef MAX_CHAR_UCS1
