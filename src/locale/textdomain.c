#include <libintl.h>

/* Message translation is not supported: the message domain cannot be changed. */

char *textdomain(const char *domainname)
{
	return "messages";
}

char *gettext(const char *msgid)
{
	return (char *)msgid;
}

char *ngettext(const char *msgid1, const char *msgid2, unsigned long int n)
{
	return (char *) ((n == 1) ? msgid1 : msgid2);
}
