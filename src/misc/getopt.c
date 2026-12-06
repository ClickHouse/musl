#define _BSD_SOURCE
#include <unistd.h>

/* getopt is removed. The variables of its interface stay,
 * so that the code that mentions them can be linked. */

char *optarg;
int optind=1, opterr=1, optopt, __optreset=0;

weak_alias(__optreset, optreset);
