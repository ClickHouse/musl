#ifndef _LOCALE_IMPL_H
#define _LOCALE_IMPL_H

#include <locale.h>
#include <stdlib.h>
#include "libc.h"
#include "pthread_impl.h"

/* Locales are not supported: the locale is always "C", and setlocale, newlocale,
 * uselocale, duplocale and freelocale do nothing. Locale definitions are never
 * loaded, and messages are never translated.
 *
 * What is left of the locale objects is an internal switch between the two
 * encodings that the multibyte conversion functions implement: the byte-oriented
 * one of the "C" locale, which every thread uses, and UTF-8, which iconv selects
 * for the duration of a conversion. */

struct __locale_map {
	char utf8;
};

extern hidden const struct __locale_map __c_dot_utf8;
extern hidden const struct __locale_struct __c_locale;
extern hidden const struct __locale_struct __c_dot_utf8_locale;

#define LCTRANS(msg, lc, loc) (msg)
#define LCTRANS_CUR(msg) (msg)

#define C_LOCALE ((locale_t)&__c_locale)
#define UTF8_LOCALE ((locale_t)&__c_dot_utf8_locale)

#define CURRENT_LOCALE (__pthread_self()->locale)

#define CURRENT_UTF8 (!!__pthread_self()->locale->cat[LC_CTYPE])

#undef MB_CUR_MAX
#define MB_CUR_MAX (CURRENT_UTF8 ? 4 : 1)

#endif
