#ifndef EZ_HTTP_SERVER_H
#define EZ_HTTP_SERVER_H

extern "C" {
#include <pthread.h>
}

extern int http_server_port;
extern int http_int_server_port;
extern char compressed_file_path[1024];

namespace HttpServer
{
    // Starts the libmicrohttpd server. With blocking == false this returns
    // once the listener is up (false if it could not be started). With
    // blocking == true it serves on the calling thread and only returns once
    // the server has been stopped.
    void *ServerThread(void *argp);
    bool Start(bool blocking = false);
    void Stop();
}

#endif
