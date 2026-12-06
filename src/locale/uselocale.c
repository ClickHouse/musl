#include "locale_impl.h"

/* Locales are not supported: a thread cannot have a locale of its own. */

locale_t __uselocale(locale_t new)
{
	return LC_GLOBAL_LOCALE;
}

weak_alias(__uselocale, uselocale);
