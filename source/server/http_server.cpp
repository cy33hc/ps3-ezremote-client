#include "server/http_server.h"

#include <microhttpd.h>
extern "C" {
#include <pthread.h>
}
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <json-c/json.h>
#include <atomic>
#include <string>
#include <vector>
#include <set>
#include <algorithm>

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

    // Serializes /__local__/ handler execution. libmicrohttpd may run request
    // handlers on its internal poll threads concurrently, while the filesystem
    // helpers (FS::Copy/Move progress globals, RmRecursive status_message) are
    // not thread-safe, so only one POST handler runs at a time.
    pthread_mutex_t g_request_mutex = PTHREAD_MUTEX_INITIALIZER;

    // Per-request state used to accumulate a POST body across libmicrohttpd's
    // incremental upload_data callbacks. Freed in RequestCompleted().
    struct RequestState
    {
        std::string body;
    };

    // Bodies are small JSON for the /__local__/ API; cap accumulation so a
    // malformed or hostile request cannot grow the buffer without bound.
    const size_t kMaxBodySize = 2 * 1024 * 1024;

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

    // Queue a JSON response. The buffer is copied by libmicrohttpd
    // (RESPMEM_MUST_COPY), so the caller may free `json` right after.
    enum MHD_Result SendJson(struct MHD_Connection *connection,
                             unsigned int status,
                             const char *json)
    {
        struct MHD_Response *response = MHD_create_response_from_buffer(
            strlen(json), (void *)json, MHD_RESPMEM_MUST_COPY);
        if (response == nullptr)
            return MHD_NO;

        MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, "application/json");
        MHD_add_response_header(response, MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, "*");

        enum MHD_Result ret = MHD_queue_response(connection, status, response);
        MHD_destroy_response(response);
        return ret;
    }

    // { "result": { "success": true, "error": null } }
    enum MHD_Result Success(struct MHD_Connection *connection)
    {
        return SendJson(connection, MHD_HTTP_OK,
                        "{ \"result\": { \"success\": true, \"error\": null } }");
    }

    // { "result": { "success": false, "error": "<msg>" } }  (msg is escaped)
    enum MHD_Result Failed(struct MHD_Connection *connection,
                           unsigned int status,
                           const std::string &msg)
    {
        json_object *envelope = json_object_new_object();
        json_object_object_add(envelope, "success", json_object_new_boolean(0));
        json_object_object_add(envelope, "error", json_object_new_string(msg.c_str()));

        json_object *result = json_object_new_object();
        json_object_object_add(result, "result", envelope);

        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, status, str);
        json_object_put(result);
        return ret;
    }

    enum MHD_Result BadRequest(struct MHD_Connection *connection, const std::string &msg)
    {
        return Failed(connection, MHD_HTTP_BAD_REQUEST, msg);
    }

    json_object *JsonGet(json_object *obj, const char *key)
    {
        if (obj == nullptr || key == nullptr)
            return nullptr;
        return json_object_object_get(obj, key);
    }

    const char *JsonStr(json_object *obj, const char *key)
    {
        json_object *value = JsonGet(obj, key);
        if (value == nullptr)
            return nullptr;
        return json_object_get_string(value);
    }

    bool JsonBool(json_object *obj, const char *key)
    {
        json_object *value = JsonGet(obj, key);
        if (value == nullptr)
            return false;
        return json_object_get_boolean(value) != 0;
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

    // ---------- filesystem helpers (ported from the PS4 server) ----------

    std::string TrimSlash(std::string path)
    {
        while (path.size() > 1 && path[path.size() - 1] == '/')
            path.erase(path.size() - 1);
        return path;
    }

    std::string BaseName(const std::string &path)
    {
        const size_t pos = path.find_last_of('/');
        if (pos == std::string::npos)
            return path;
        return path.substr(pos + 1);
    }

    // "rwxr-xr-x" (optionally with a leading 'd'/'-') -> mode bits, or -1.
    int ParseRights(const char *rights)
    {
        std::string text(rights);
        if (text.size() == 10 && (text[0] == 'd' || text[0] == '-'))
            text = text.substr(1);
        if (text.size() != 9)
            return -1;

        int mode = 0;
        for (int i = 0; i < 9; i++)
        {
            const char c = text[i];
            if (c == 'r' || c == 'w' || c == 'x' || c == 's' || c == 't')
                mode |= 1 << (8 - i);
            else if (c != '-' && c != ' ')
                return -1;
        }
        return mode;
    }

    void AddConflict(json_object *conflicts, const std::string &src, const std::string &dest)
    {
        json_object *entry = json_object_new_object();
        json_object_object_add(entry, "src", json_object_new_string(src.c_str()));
        json_object_object_add(entry, "dest", json_object_new_string(dest.c_str()));
        json_object_array_add(conflicts, entry);
    }

    bool CopyTree(const std::string &src, const std::string &dest,
                  const std::set<std::string> &skip, bool overwrite, int depth = 0)
    {
        // A symlinked loop would otherwise recurse until the stack dies.
        if (depth > 64)
            return false;
        if (skip.count(TrimSlash(src)) > 0)
            return true;

        if (FS::IsFolder(src) != 1)
        {
            if (!overwrite && FS::FileExists(dest.c_str()))
                return true;
            return FS::Copy(src, dest.c_str());
        }

        if (FS::FileExists(dest.c_str()))
            FS::Rm(dest.c_str());
        FS::MkDirs(dest.c_str());

        int err = 0;
        std::vector<DirEntry> entries = FS::ListDir(src, &err);
        if (err)
            return false;

        bool ok = true;
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (!entries[i].selectable)
                continue;
            if (!CopyTree(entries[i].path, TrimSlash(dest) + "/" + entries[i].name, skip, overwrite, depth + 1))
                ok = false;
        }
        return ok;
    }

    // Moves src to dest. A rename handles the common case; when the target
    // folder already exists the trees are merged instead.
    bool MoveTree(const std::string &src, const std::string &dest,
                  const std::set<std::string> &skip, bool overwrite, int depth = 0)
    {
        if (depth > 64)
            return false;
        if (skip.count(TrimSlash(src)) > 0)
            return true;

        // A file already at the target is kept unless the caller said to take
        // it; folders always merge.
        if (!overwrite && FS::FileExists(dest.c_str()))
            return true;

        if (rename(src.c_str(), dest.c_str()) == 0)
            return true;

        if (FS::IsFolder(src) != 1)
        {
            // Cross-device move: the source is only removed once the copy
            // finished, so a failure leaves it intact.
            if (!FS::Copy(src, dest.c_str()))
                return false;
            FS::Rm(src.c_str());
            return true;
        }

        FS::MkDirs(dest.c_str());

        int err = 0;
        std::vector<DirEntry> entries = FS::ListDir(src, &err);
        if (err)
            return false;

        bool ok = true;
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (!entries[i].selectable)
                continue;
            if (!MoveTree(entries[i].path, TrimSlash(dest) + "/" + entries[i].name, skip, overwrite, depth + 1))
                ok = false;
        }

        if (ok)
            FS::RmDir(src.c_str());
        return ok;
    }

    // Collects the files a copy would overwrite, including those nested inside
    // folders, so the page can ask per file.
    void ProbeConflicts(const std::string &src, const std::string &dest,
                        json_object *conflicts, int depth = 0)
    {
        if (depth > 64)
            return;

        if (FS::IsFolder(src) != 1)
        {
            if (FS::FileExists(dest.c_str()))
                AddConflict(conflicts, src, dest);
            return;
        }

        if (FS::FileExists(dest.c_str()))
        {
            // A file where the folder should go.
            AddConflict(conflicts, src, dest);
            return;
        }

        if (!FS::FolderExists(dest.c_str()))
            return;

        int err = 0;
        std::vector<DirEntry> entries = FS::ListDir(src, &err);
        if (err)
            return;

        for (size_t i = 0; i < entries.size(); i++)
        {
            if (!entries[i].selectable)
                continue;
            ProbeConflicts(entries[i].path, TrimSlash(dest) + "/" + entries[i].name, conflicts, depth + 1);
        }
    }

    // ---------- /__local__/ endpoint handlers (Phase 1: file-browser core) ----------

    enum MHD_Result HandleList(struct MHD_Connection *connection, json_object *body)
    {
        const char *path = JsonStr(body, "path");
        if (path == nullptr)
            return BadRequest(connection, "Required path parameter missing");

        const char *only_folders = JsonStr(body, "onlyFolders");
        const bool onlyFolders = only_folders != nullptr && strcasecmp(only_folders, "true") == 0;

        int err = 0;
        std::vector<DirEntry> files = FS::ListDir(path, &err);

        json_object *json_files = json_object_new_array();
        for (size_t i = 0; i < files.size(); i++)
        {
            const DirEntry &entry = files[i];
            if (onlyFolders && !entry.isDir)
                continue;
            if (strcmp(entry.name.c_str(), "..") == 0)
                continue;

            char display_date[32];
            snprintf(display_date, sizeof(display_date), "%04d-%02d-%02d %02d:%02d:%02d",
                     entry.modified.year, entry.modified.month, entry.modified.day,
                     entry.modified.hours, entry.modified.minutes, entry.modified.seconds);

            char size_str[32];
            if (entry.isDir)
                size_str[0] = '\0';
            else
                snprintf(size_str, sizeof(size_str), "%llu", (unsigned long long)entry.file_size);

            json_object *new_file = json_object_new_object();
            json_object_object_add(new_file, "name", json_object_new_string(entry.name.c_str()));
            json_object_object_add(new_file, "rights", json_object_new_string(entry.rights));
            json_object_object_add(new_file, "date", json_object_new_string(display_date));
            json_object_object_add(new_file, "size", json_object_new_string(size_str));
            json_object_object_add(new_file, "type", json_object_new_string(entry.isDir ? "dir" : "file"));
            json_object_array_add(json_files, new_file);
        }

        json_object *result = json_object_new_object();
        json_object_object_add(result, "result", json_files);
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    enum MHD_Result HandleCreateFolder(struct MHD_Connection *connection, json_object *body)
    {
        const char *new_path = JsonStr(body, "newPath");
        if (new_path == nullptr)
            return BadRequest(connection, "Required newPath parameter missing");

        FS::MkDirs(new_path);
        return Success(connection);
    }

    enum MHD_Result HandleRename(struct MHD_Connection *connection, json_object *body)
    {
        const char *item = JsonStr(body, "item");
        const char *new_item_path = JsonStr(body, "newItemPath");
        if (item == nullptr || new_item_path == nullptr)
            return BadRequest(connection, "Required item or newItemPath parameter missing");

        FS::Rename(item, new_item_path);
        return Success(connection);
    }

    enum MHD_Result HandleRemove(struct MHD_Connection *connection, json_object *body)
    {
        json_object *items = JsonGet(body, "items");
        if (items == nullptr || json_object_get_type(items) != json_type_array)
            return BadRequest(connection, "Required items parameter missing");

        std::string failed_items;
        const size_t len = json_object_array_length(items);
        for (size_t i = 0; i < len; i++)
        {
            const char *item = json_object_get_string(json_object_array_get_idx(items, i));
            if (item == nullptr)
                continue;
            const int ret = FS::RmRecursive(item);
            if (ret <= 0)
                failed_items += std::string(item) + ",";
        }

        if (!failed_items.empty())
            return Failed(connection, MHD_HTTP_OK,
                          "One or more file(s) failed to delete. " + failed_items);
        return Success(connection);
    }

    enum MHD_Result HandleNewFile(struct MHD_Connection *connection, json_object *body)
    {
        const char *path = JsonStr(body, "path");
        if (path == nullptr)
            return BadRequest(connection, "Required path parameter missing");

        const int file = FS::Create(path);
        if (file < 0)
            return Failed(connection, MHD_HTTP_OK, "Cannot create this file");
        FS::Close(file);
        return Success(connection);
    }

    enum MHD_Result HandleGetContent(struct MHD_Connection *connection, json_object *body)
    {
        const char *item = JsonStr(body, "item");
        if (item == nullptr)
            return BadRequest(connection, "Required item parameter missing");

        std::vector<char> content = FS::Load(item);
        const char *content_str = content.empty() ? "" : content.data();

        json_object *result = json_object_new_object();
        json_object_object_add(result, "result", json_object_new_string(content_str));
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    enum MHD_Result HandleEdit(struct MHD_Connection *connection, json_object *body)
    {
        const char *item = JsonStr(body, "item");
        json_object *content_obj = JsonGet(body, "content");
        if (item == nullptr || content_obj == nullptr)
            return BadRequest(connection, "Required item or content parameter missing");

        const char *content = json_object_get_string(content_obj);
        const int content_len = json_object_get_string_len(content_obj);

        if (!FS::Save(item, content, (uint32_t)content_len))
            return Failed(connection, MHD_HTTP_OK, "Failed to save content to file.");
        return Success(connection);
    }

    enum MHD_Result HandleChmod(struct MHD_Connection *connection, json_object *body)
    {
        const char *path = JsonStr(body, "path");
        const char *rights = JsonStr(body, "rights");
        if (path == nullptr || rights == nullptr)
            return BadRequest(connection, "Required path and rights parameters missing");

        const int mode = ParseRights(rights);
        if (mode < 0)
            return Failed(connection, MHD_HTTP_OK, "Expected rights like rwxr-xr-x");

        if (chmod(path, (mode_t)mode) != 0)
            return Failed(connection, MHD_HTTP_OK, "Could not change permissions");
        return Success(connection);
    }

    // Shared by /__local__/copy and /__local__/move. The browser cannot see the
    // console's overwrite prompt, so existing targets are reported back as
    // conflicts and the page asks per file; `probe` reports conflicts without
    // touching anything.
    enum MHD_Result HandleCopyMove(struct MHD_Connection *connection, json_object *body, bool is_move)
    {
        json_object *items = JsonGet(body, "items");
        const char *new_path = JsonStr(body, "newPath");
        if (items == nullptr || json_object_get_type(items) != json_type_array || new_path == nullptr)
            return BadRequest(connection, "Required items or newPath parameter missing");

        const bool overwrite = JsonBool(body, "overwrite");
        const bool probe = JsonBool(body, "probe");

        std::set<std::string> skip;
        json_object *skip_obj = JsonGet(body, "skip");
        if (skip_obj != nullptr && json_object_get_type(skip_obj) == json_type_array)
        {
            const size_t skip_len = json_object_array_length(skip_obj);
            for (size_t i = 0; i < skip_len; i++)
            {
                const char *entry = json_object_get_string(json_object_array_get_idx(skip_obj, i));
                if (entry != nullptr)
                    skip.insert(TrimSlash(entry));
            }
        }

        json_object *conflicts = json_object_new_array();
        std::string failed_items;

        const size_t len = json_object_array_length(items);
        for (size_t i = 0; i < len; i++)
        {
            const char *item = json_object_get_string(json_object_array_get_idx(items, i));
            if (item == nullptr)
                continue;

            const std::string name = BaseName(item);
            const bool is_dir = FS::IsFolder(item) == 1;
            const std::string dest_path = TrimSlash(new_path) + "/" + name;

            // Already there: nothing to do.
            if (TrimSlash(dest_path) == TrimSlash(item))
                continue;
            // Never move a folder into itself.
            if (is_dir && TrimSlash(dest_path).compare(0, TrimSlash(item).size(), TrimSlash(item)) == 0)
                continue;
            if (skip.count(TrimSlash(item)) > 0)
                continue;

            if (probe)
            {
                ProbeConflicts(item, dest_path, conflicts);
                continue;
            }

            if (!overwrite && (FS::FileExists(dest_path.c_str()) || FS::FolderExists(dest_path.c_str())))
            {
                AddConflict(conflicts, item, dest_path);
                continue;
            }

            const bool ok = is_move
                                ? MoveTree(item, dest_path, skip, overwrite)
                                : CopyTree(item, dest_path, skip, overwrite);
            if (!ok)
                failed_items += std::string(item) + ",";
        }

        if (!failed_items.empty())
        {
            json_object_put(conflicts);
            const std::string verb = is_move ? "move" : "copy";
            return Failed(connection, MHD_HTTP_OK,
                          "One or more file(s) failed to " + verb + ". " + failed_items);
        }

        // Success shape (top level, not wrapped in "result"):
        //   { "success": true, "conflicts": [ ... ] }
        json_object *result = json_object_new_object();
        json_object_object_add(result, "success", json_object_new_boolean(1));
        json_object_object_add(result, "conflicts", conflicts); // ownership transferred
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // Frees the per-request body buffer. Called by libmicrohttpd when a request
    // completes or is aborted, so an interrupted POST does not leak.
    void RequestCompleted(void *cls, struct MHD_Connection *connection,
                          void **req_cls, enum MHD_RequestTerminationCode toe)
    {
        (void)cls;
        (void)connection;
        (void)toe;
        if (req_cls != nullptr && *req_cls != nullptr)
        {
            delete static_cast<RequestState *>(*req_cls);
            *req_cls = nullptr;
        }
    }

    // GET / HEAD: no request body, handled immediately on the first callback.
    enum MHD_Result HandleGet(struct MHD_Connection *connection, const char *url, const char *method)
    {
        const bool is_get = strcmp(method, MHD_HTTP_METHOD_GET) == 0;

        if (strcmp(url, "/version") == 0)
            return SendText(connection, MHD_HTTP_OK, kVersion, "text/plain");

        if (strcmp(url, "/stop") == 0)
        {
            if (!is_get)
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

        // ---- static web UI ----
        // The server's "/" root context is the web assets directory
        // (WEB_ASSETS_DIR). "/" serves index.html and every other path maps to
        // the file of the same name underneath.
        if (strcmp(url, "/") == 0)
            return ServeWebFile(connection, std::string(WEB_ASSETS_DIR) + "/index.html");

        const char *rel = url + 1;
        if (IsSafeWebPath(rel))
            return ServeWebFile(connection, std::string(WEB_ASSETS_DIR) + "/" + rel);

        return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");
    }

    // POST: dispatch a /__local__/ endpoint once the body has been accumulated.
    enum MHD_Result HandlePost(struct MHD_Connection *connection, const char *url, json_object *body)
    {
        pthread_mutex_lock(&g_request_mutex);

        enum MHD_Result ret;
        if (strcmp(url, "/__local__/list") == 0)
            ret = HandleList(connection, body);
        else if (strcmp(url, "/__local__/createFolder") == 0)
            ret = HandleCreateFolder(connection, body);
        else if (strcmp(url, "/__local__/rename") == 0)
            ret = HandleRename(connection, body);
        else if (strcmp(url, "/__local__/remove") == 0)
            ret = HandleRemove(connection, body);
        else if (strcmp(url, "/__local__/copy") == 0)
            ret = HandleCopyMove(connection, body, false);
        else if (strcmp(url, "/__local__/move") == 0)
            ret = HandleCopyMove(connection, body, true);
        else if (strcmp(url, "/__local__/newfile") == 0)
            ret = HandleNewFile(connection, body);
        else if (strcmp(url, "/__local__/getContent") == 0)
            ret = HandleGetContent(connection, body);
        else if (strcmp(url, "/__local__/edit") == 0)
            ret = HandleEdit(connection, body);
        else if (strcmp(url, "/__local__/chmod") == 0)
            ret = HandleChmod(connection, body);
        else
            ret = SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");

        pthread_mutex_unlock(&g_request_mutex);
        json_object_put(body);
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

        if (url == nullptr || method == nullptr)
            return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");

        // GET / HEAD carry no body: serve them straight away.
        if (strcmp(method, MHD_HTTP_METHOD_GET) == 0 ||
            strcmp(method, MHD_HTTP_METHOD_HEAD) == 0)
        {
            return HandleGet(connection, url, method);
        }

        // POST: libmicrohttpd calls us once when the headers arrive
        // (*con_cls == NULL, no data), once per body chunk, and a final time
        // when the request is complete (*con_cls set, no data left). Accumulate
        // the body, then dispatch on the final call.
        RequestState *state = static_cast<RequestState *>(*con_cls);
        if (state == nullptr)
        {
            state = new RequestState();
            *con_cls = state;
            return MHD_YES; // ask libmicrohttpd to keep sending the body
        }

        if (*upload_data_size != 0)
        {
            if (state->body.size() < kMaxBodySize)
            {
                const size_t room = kMaxBodySize - state->body.size();
                const size_t take = (*upload_data_size < room) ? *upload_data_size : room;
                state->body.append(upload_data, take);
            }
            *upload_data_size = 0; // consumed
            return MHD_YES;
        }

        // Final call: the body is complete.
        json_object *body = json_tokener_parse(state->body.c_str());
        if (body == nullptr)
            return BadRequest(connection, "Invalid payload");

        return HandlePost(connection, url, body);
    }
}

namespace HttpServer
{
    void *ServerThread(void *argp)
    {
        (void)argp;

        signal(SIGPIPE, SIG_IGN);

        pthread_mutex_lock(&g_state_mutex);
        g_server_thread = pthread_self();
        pthread_mutex_unlock(&g_state_mutex);

        g_thread_active.store(true);

        g_daemon = MHD_start_daemon(MHD_USE_POLL_INTERNAL_THREAD,
                                    http_server_port,
                                    nullptr, nullptr,
                                    &HandleRequest, nullptr,
                                    MHD_OPTION_NOTIFY_COMPLETED, &RequestCompleted, nullptr,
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

        if (pthread_equal(pthread_self(), server_thread))
            return;

        while (g_thread_active.load())
            usleep(1000);
    }
}