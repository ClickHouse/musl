#ifndef STDLIB_H
#define STDLIB_H

#include "../../include/stdlib.h"

/* The program does not get wctomb, but stdio and iconv use it. Inside libc
 * its name stands for this hidden function. */
#define wctomb __wctomb
hidden int __wctomb(char *, wchar_t);

/* The program gets no variable from getenv (see src/env/getenv.c), but libc
 * reads TZ, PATH for execvp, HOME for glob and so on. Inside libc its name
 * stands for this hidden function, which does the lookup. */
#define getenv __getenv
hidden char *__getenv(const char *);

hidden int __putenv(char *, size_t, char *);
hidden void __env_rm_add(char *, char *);
hidden int __mkostemps(char *, int, int);
hidden int __ptsname_r(int, char *, size_t);
hidden char *__randname(char *);
hidden void __qsort_r (void *, size_t, size_t, int (*)(const void *, const void *, void *), void *);

hidden void *__libc_malloc(size_t);
hidden void *__libc_malloc_impl(size_t);
hidden void *__libc_calloc(size_t, size_t);
hidden void *__libc_realloc(void *, size_t);
hidden void __libc_free(void *);

#endif
