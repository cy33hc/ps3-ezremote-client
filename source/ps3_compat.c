/* PS3/PSL1GHT compatibility shims for symbols referenced by portlibs
 * (currently libsmb2's SMB2 server code) that newlib does not provide. */

#include <sys/types.h>

/* libsmb2's smb2_serve_port() calls gethostname(); the PS3 SDK has no such
 * function and this client only uses the SMB2 client side, so report failure. */
int gethostname(char *name, size_t len)
{
	(void)name;
	(void)len;
	return -1;
}
