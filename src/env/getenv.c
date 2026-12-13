#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The lookup. Inside libc the name getenv stands for this function (see
 * src/include/stdlib.h). */
char *__getenv(const char *name)
{
	size_t l = __strchrnul(name, '=') - name;
	if (l && !name[l] && __environ)
		for (char **e = __environ; *e; e++)
			if (!strncmp(name, *e, l) && l[*e] == '=')
				return *e + l+1;
	return 0;
}

/* The program reads the environment under this name, in the places that are
 * meant to read it. It is not declared in the public headers: such a place
 * declares it itself. */
weak_alias(__getenv, __clickhouse_getenv);

#undef getenv

/* For everything else no variable is set. The libraries linked into the
 * program read variables that the program does not know about, and that
 * change what it does: proxies, the locations of configuration files and of
 * plugins, debugging switches. They get the same answer as in an empty
 * environment. The environment itself is intact: environ, setenv, and what
 * exec and posix_spawn pass to a child do not change. */
char *getenv(const char *name)
{
	return 0;
}
