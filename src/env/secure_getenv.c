#define _GNU_SOURCE
#include <stdlib.h>

/* Like getenv, see getenv.c: no variable is set for the program. */
char *secure_getenv(const char *name)
{
	return 0;
}
