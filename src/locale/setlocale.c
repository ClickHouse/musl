#include <locale.h>

/* Locales are not supported: the locale is always "C", whatever is requested. */

char *setlocale(int cat, const char *name)
{
	if ((unsigned)cat > LC_ALL) return 0;
	return "C";
}
