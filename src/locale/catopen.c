#include <nl_types.h>
#include <errno.h>

/* Message catalogs are not supported: there is never a catalog to open. */

nl_catd catopen(const char *name, int oflag)
{
	errno = ENOENT;
	return (nl_catd)-1;
}
