/* Smoke test: minimal libmicrohttpd server for PS3.
 * Build: see build notes. Run on PS3 (or under a PS3 environment).
 */
#include <microhttpd.h>
#include <net/net.h> /* netInitialize() - required before any socket use */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char page[] =
  "<html><head><title>libmicrohttpd on PS3</title></head>"
  "<body><h1>Hello from the PS3!</h1>"
  "<p>libmicrohttpd 1.0.11 cross-built with the PS3DEV SDK.</p>"
  "</body></html>";

static enum MHD_Result
ahc (void *cls,
     struct MHD_Connection *connection,
     const char *url,
     const char *method,
     const char *version,
     const char *upload_data,
     size_t *upload_data_size,
     void **con_cls)
{
  struct MHD_Response *response;
  int ret;

  (void) cls;
  (void) url;
  (void) method;
  (void) version;
  (void) upload_data;
  (void) upload_data_size;
  (void) con_cls;

  response = MHD_create_response_from_buffer (sizeof (page) - 1,
                                              page,
                                              MHD_RESPMEM_PERSISTENT);
  if (NULL == response)
    return MHD_NO;
  ret = MHD_queue_response (connection, MHD_HTTP_OK, response);
  MHD_destroy_response (response);
  return ret;
}

int
main (void)
{
  struct MHD_Daemon *daemon;
  s32 nret;

  /* Initialize the PS3 network stack (sys_net module).  The SDK does
     not do this automatically - every homebrew app that uses sockets
     must call netInitialize() first. */
  nret = netInitialize ();
  if (0 != nret)
    fprintf (stderr, "netInitialize failed: %d\n", (int) nret);

  /* The PS3 SDK has no MSG_NOSIGNAL: ignore SIGPIPE so that sending
     on a closed connection returns EPIPE instead of killing us. */
  signal (SIGPIPE, SIG_IGN);

  /* PS3: the poll backend is required - the SDK's select() is broken
     and POSIX socket handles cannot index fd_set bitmasks. */
  daemon = MHD_start_daemon (MHD_USE_POLL_INTERNALLY,
                             28080,
                             NULL, NULL,
                             &ahc, NULL,
                             MHD_OPTION_END);
  if (NULL == daemon)
    {
      fprintf (stderr, "MHD_start_daemon failed\n");
      return 1;
    }

  printf ("libmicrohttpd PS3 smoke test: listening on port 28080, "
          "press Ctrl+C to stop\n");

  for (;;)
    sleep (3600); /* the SDK has no pause(); sleep() is in libsysbase */

  MHD_stop_daemon (daemon);
  return 0;
}
