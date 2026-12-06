#include "locale_impl.h"

locale_t __duplocale(locale_t old)
{
	return C_LOCALE;
}

weak_alias(__duplocale, duplocale);
