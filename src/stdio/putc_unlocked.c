#include "stdio_impl.h"

/* putc_unlocked is removed. Its other names stay. */

static int do_putc_unlocked(int c, FILE *f)
{
	return putc_unlocked(c, f);
}

weak_alias(do_putc_unlocked, fputc_unlocked);
weak_alias(do_putc_unlocked, _IO_putc_unlocked);
