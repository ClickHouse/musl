#include "locale_impl.h"

/* Locales are not supported: every locale object is the "C" locale. */

locale_t __newlocale(int mask, const char *name, locale_t loc)
{
	return C_LOCALE;
}

weak_alias(__newlocale, newlocale);
