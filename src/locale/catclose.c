#include <nl_types.h>
#include <errno.h>

int catclose (nl_catd catd)
{
	errno = EBADF;
	return -1;
}
