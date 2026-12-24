#include "server/http_server.h"

#include <microhttpd.h>
extern "C" {
#include <pthread.h>
}
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <atomic>
#include <string>
#include <vector>

#include "config.h"
#include "fs.h"
#include "gui.h"

int http_server_port = 9090;
int http_int_server_port = 6701;
char compressed_file_path[1024] = {0};

namespace
{
    // Reported by /version. Keep in sync with sfo.xml.
    const char kVersion[] = "1.17";

    // State shared with /stop, which runs on libmicrohttpd's worker thread.
    // The worker only raises the flags; ServerThread owns the daemon and is
    // the only thread that calls MHD_stop_daemon().
    std::atomic<bool> g_stop_requested{false};
    std::atomic<bool> g_server_running{false};
    std::atomic<bool> g_thread_active{false};
    std::atomic<int> g_start_result{0}; // 0 pending, 1 started, -1 failed

    pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_t g_server_thread;
    MHD_Daemon *g_daemon = nullptr;

    enum MHD_Result SendText(struct MHD_Connection *connection,
                             unsigned int status,
                             const char *body,
                             const char *content_type)
    {
        struct MHD_Response *response = MHD_create_response_from_buffer(
            strlen(body), (void *)body, MHD_RESPMEM_PERSISTENT);
        if (response == nullptr)
            return MHD_NO;

        MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, content_type);
        MHD_add_response_header(response, MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, "*");

        enum MHD_Result ret = MHD_queue_response(connection, status, response);
        MHD_destroy_response(response);
        return ret;
    }

    const char *ContentTypeForPath(const std::string &path)
    {
        const size_t dot = path.find_last_of('.');
        if (dot == std::string::npos)
            return "application/octet-stream";

        const std::string ext = path.substr(dot);
        if (ext == ".html" || ext == ".htm")
            return "text/html; charset=utf-8";
        if (ext == ".js" || ext == ".mjs")
            return "text/javascript; charset=utf-8";
        if (ext == ".css")
            return "text/css; charset=utf-8";
        if (ext == ".json")
            return "application/json";
        if (ext == ".txt" || ext == ".ini")
            return "text/plain; charset=utf-8";
        if (ext == ".png")
            return "image/png";
        if (ext == ".jpg" || ext == ".jpeg")
            return "image/jpeg";
        if (ext == ".gif")
            return "image/gif";
        if (ext == ".svg")
            return "image/svg+xml";
        if (ext == ".ico")
            return "image/vnd.microsoft.icon";
        if (ext == ".ttf")
            return "font/ttf";
        if (ext == ".woff")
            return "font/woff";
        if (ext == ".woff2")
            return "font/woff2";
        return "application/octet-stream";
    }

    // True when the path stays inside the web assets directory (no ".." or
    // absolute escape), so a crafted URL can never read outside WEB_ASSETS_DIR.
    bool IsSafeWebPath(const char *path)
    {
        if (path == nullptr || path[0] == '\0')
            return false;
        if (strstr(path, "..") != nullptr)
            return false;
        return true;
    }

    // Serve a file from the package's web assets directory. The buffer is
    // copied by libmicrohttpd (RESPMEM_MUST_COPY) because the response is
    // sent asynchronously after this handler returns.
    enum MHD_Result ServeWebFile(struct MHD_Connection *connection, const std::string &path)
    {
        if (!FS::FileExists(path))
            return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");

        const int64_t size = FS::GetSize(path);
        if (size < 0)
            return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");

        std::vector<char> data = FS::Load(path);
        if (data.empty())
            return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");

        struct MHD_Response *response = MHD_create_response_from_buffer(
            (size_t)size, data.data(), MHD_RESPMEM_MUST_COPY);
        if (response == nullptr)
            return SendText(connection, MHD_HTTP_INTERNAL_SERVER_ERROR, "Internal Server Error", "text/plain");

        MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, ContentTypeForPath(path));
        MHD_add_response_header(response, MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, "*");

        enum MHD_Result ret = MHD_queue_response(connection, MHD_HTTP_OK, response);
        MHD_destroy_response(response);
        return ret;
    }

    enum MHD_Result HandleRequest(void *cls,
                                  struct MHD_Connection *connection,
                                  const char *url,
                                  const char *method,
                                  const char *version,
                                  const char *upload_data,
                                  size_t *upload_data_size,
                                  void **con_cls)
    {
        (void)cls;
        (void)version;
        (void)upload_data;
        (void)upload_data_size;
        (void)con_cls;

        if (url == nullptr || method == nullptr)
            return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");

        if (strcmp(url, "/version") == 0)
        {
            if (strcmp(method, MHD_HTTP_METHOD_GET) != 0)
                return SendText(connection, MHD_HTTP_METHOD_NOT_ALLOWED,
                                "Method Not Allowed", "text/plain");
            return SendText(connection, MHD_HTTP_OK, kVersion, "text/plain");
        }

        if (strcmp(url, "/stop") == 0)
        {
            if (strcmp(method, MHD_HTTP_METHOD_GET) != 0)
                return SendText(connection, MHD_HTTP_METHOD_NOT_ALLOWED,
                                "Method Not Allowed", "text/plain");

            // Queue the reply first, then ask ServerThread to shut the daemon
            // down. Stop() must not be called here: it waits for ServerThread,
            // which in turn waits for this callback to return.
            enum MHD_Result ret = SendText(connection, MHD_HTTP_OK, "Stopping", "text/plain");
            if (ret == MHD_YES)
            {
                done = true;
                g_stop_requested.store(true);
            }
            return ret;
        }

        // ---- static web UI (ported from ps4-ezremote-client) ----
        // The server's "/" root context is the web assets directory
        // (WEB_ASSETS_DIR). Requests are resolved relative to it: "/" serves
        // index.html, and every other path maps to the file of the same name
        // underneath (e.g. /index-<hash>.js, /images/icon0.png,
        // /favicon.ico). HEAD is allowed too; libmicrohttpd suppresses the
        // body for HEAD automatically.
        const bool is_get = strcmp(method, MHD_HTTP_METHOD_GET) == 0;
        const bool is_head = strcmp(method, MHD_HTTP_METHOD_HEAD) == 0;
        if (is_get || is_head)
        {
            if (strcmp(url, "/") == 0)
                return ServeWebFile(connection, std::string(WEB_ASSETS_DIR) + "/index.html");

            // Strip the leading '/' and resolve the rest under the web root.
            const char *rel = url + 1;
            if (IsSafeWebPath(rel))
                return ServeWebFile(connection, std::string(WEB_ASSETS_DIR) + "/" + rel);
        }

        return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");
    }
}

namespace HttpServer
{
    void *ServerThread(void *argp)
    {
        (void)argp;

        // The PS3 SDK has no MSG_NOSIGNAL; a client that goes away must not
        // take the process down with SIGPIPE.
        signal(SIGPIPE, SIG_IGN);

        pthread_mutex_lock(&g_state_mutex);
        g_server_thread = pthread_self();
        pthread_mutex_unlock(&g_state_mutex);

        g_thread_active.store(true);

        // PS3's select() is broken and socket handles cannot index fd_set, so
        // libmicrohttpd must use its poll backend (it is forced on PS3 anyway).
        g_daemon = MHD_start_daemon(MHD_USE_POLL_INTERNAL_THREAD,
                                    http_server_port,
                                    nullptr, nullptr,
                                    &HandleRequest, nullptr,
                                    MHD_OPTION_END);
        if (g_daemon == nullptr)
        {
            g_start_result.store(-1);
            g_server_running.store(false);
            g_thread_active.store(false);
            return nullptr;
        }

        g_server_running.store(true);
        g_start_result.store(1);

        // libmicrohttpd serves on its own internal poll thread. Wait here
        // until /stop or Stop() asks us to tear the daemon down.
        while (!g_stop_requested.load())
            usleep(100000);

        // Let the /stop response finish leaving the socket before closing.
        usleep(100000);

        MHD_stop_daemon(g_daemon);
        g_daemon = nullptr;
        g_server_running.store(false);
        g_thread_active.store(false);
        return nullptr;
    }

    bool Start(bool blocking)
    {
        pthread_mutex_lock(&g_state_mutex);
        if (g_thread_active.load())
        {
            // Already serving (or starting).
            pthread_mutex_unlock(&g_state_mutex);
            return true;
        }
        g_stop_requested.store(false);
        g_start_result.store(0);
        g_thread_active.store(true);
        pthread_mutex_unlock(&g_state_mutex);

        if (blocking)
        {
            // Serve on the caller's thread; ServerThread returns after /stop.
            ServerThread(nullptr);
            return g_start_result.load() > 0;
        }

        if (pthread_create(&g_server_thread, nullptr, ServerThread, nullptr) != 0)
        {
            g_thread_active.store(false);
            g_start_result.store(-1);
            return false;
        }

        // Wait for MHD_start_daemon() to succeed or fail so the caller gets a
        // real answer instead of a thread that died on a busy port.
        while (g_start_result.load() == 0)
            usleep(1000);

        return g_start_result.load() > 0;
    }

    void Stop()
    {
        pthread_mutex_lock(&g_state_mutex);
        pthread_t server_thread = g_server_thread;
        bool active = g_thread_active.load();
        pthread_mutex_unlock(&g_state_mutex);

        g_stop_requested.store(true);

        if (!active)
            return;

        // Called from the server thread itself: just raise the flag and let
        // ServerThread finish its loop. Called from anywhere else: wait for
        // ServerThread to stop the daemon before we return, so the caller can
        // tear down the network stack safely. PTE's pthread_join busy-polls,
        // so wait on the flag with a short sleep instead.
        if (pthread_equal(pthread_self(), server_thread))
            return;

        while (g_thread_active.load())
            usleep(1000);
    }
}
