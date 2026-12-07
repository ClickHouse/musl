#ifndef WCHAR_H
#define WCHAR_H

#define __DEFINED_struct__IO_FILE

#include "../../include/wchar.h"

/* The program does not get these functions (without a conversion state argument
 * they keep one in a static object), but libc needs them itself: stdio for wide
 * streams and formats, iconv for UTF-8, the resolver to validate host names.
 * Inside libc their names stand for the hidden functions below. */
#define mbrtowc __mbrtowc
#define mbsrtowcs __mbsrtowcs
#define mbsnrtowcs __mbsnrtowcs
#define wcsrtombs __wcsrtombs

hidden size_t __mbrtowc(wchar_t *restrict, const char *restrict, size_t, mbstate_t *restrict);
hidden size_t __mbsrtowcs(wchar_t *restrict, const char **restrict, size_t, mbstate_t *restrict);
hidden size_t __mbsnrtowcs(wchar_t *restrict, const char **restrict, size_t, size_t, mbstate_t *restrict);
hidden size_t __wcsrtombs(char *restrict, const wchar_t **restrict, size_t, mbstate_t *restrict);

#endif

