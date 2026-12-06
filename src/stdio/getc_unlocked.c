#include "stdio_impl.h"

/* getc_unlocked is removed. Its other names stay. */

static int do_getc_unlocked(FILE *f)
{
	return getc_unlocked(f);
}

weak_alias (do_getc_unlocked, fgetc_unlocked);
weak_alias (do_getc_unlocked, _IO_getc_unlocked);
