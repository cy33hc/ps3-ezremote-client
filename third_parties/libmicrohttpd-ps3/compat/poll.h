/* PS3 (PS3DEV SDK) compat shim: the SDK provides poll() in
   <net/poll.h>, not in a top-level <poll.h>.  Putting this directory
   on the include path lets autoconf's poll.h check (and libmicrohttpd's
   #include <poll.h>, guarded by HAVE_POLL_H && HAVE_POLL) find it,
   which enables the poll backend.

   The poll backend is REQUIRED on PS3: the SDK's select() is broken
   (even select(0, NULL, NULL, NULL, &tv) returns EINVAL), and POSIX
   socket() returns huge tagged handles (0x4000000F...) that cannot
   index an fd_set bitmask anyway - but poll() takes an explicit fd
   array and works fine with those handles (verified on hardware). */
#ifndef MHD_PS3_POLL_SHIM_H
#define MHD_PS3_POLL_SHIM_H

#include <net/poll.h>

#endif /* MHD_PS3_POLL_SHIM_H */