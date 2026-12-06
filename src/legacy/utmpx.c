#define _GNU_SOURCE
#include <utmpx.h>

/* The other functions of utmpx.h and utmp.h are removed. */

void updwtmpx(const char *f, const struct utmpx *u)
{
}
