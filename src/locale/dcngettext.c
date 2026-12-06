#include <libintl.h>

/* Message translation is not supported: every message is returned as is. */

char *bindtextdomain(const char *domainname, const char *dirname)
{
	if (!domainname) return 0;
	return (char *)dirname;
}

char *dcngettext(const char *domainname, const char *msgid1, const char *msgid2, unsigned long int n, int category)
{
	return (char *) ((n == 1) ? msgid1 : msgid2);
}

char *dcgettext(const char *domainname, const char *msgid, int category)
{
	return (char *)msgid;
}

char *dngettext(const char *domainname, const char *msgid1, const char *msgid2, unsigned long int n)
{
	return (char *) ((n == 1) ? msgid1 : msgid2);
}

char *dgettext(const char *domainname, const char *msgid)
{
	return (char *)msgid;
}
