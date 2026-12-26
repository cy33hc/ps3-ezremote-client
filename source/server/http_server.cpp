#include "server/http_server.h"

#include <microhttpd.h>
extern "C" {
#include <pthread.h>
}
#include <signal.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <json-c/json.h>
#include <openssl/rand.h>
#include <atomic>
#include <memory>
#include <map>
#include <string>
#include <vector>
#include <set>
#include <algorithm>

#include "actions.h"
#include "activity.h"
#include "clients/baseclient.h"
#include "config.h"
#include "fs.h"
#include "gui.h"
#include "installer.h"
#include "lang.h"
#include "remote_pool.h"
#include "sfo.h"
#include "util.h"
#include "zip_util.h"

int http_server_port = 9090;
int http_int_server_port = 6701;
char compressed_file_path[1024] = {0};

namespace
{
    // Reported by /version. Keep in sync with sfo.xml.
    const char kVersion[] = "1.17";

    // State shared with stop the server.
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

    // Serializes site-profile access from HTTP threads: /__local__/server and
    // /server/select mutate site_settings/web_last_site while remote handlers
    // snapshot them outside the request mutex (REMOTE_ENDPOINTS_PLAN §5.2).
    // The native UI also mutates site_settings on connect/exit without this
    // lock; it at least keeps HTTP-vs-HTTP races out, and snapshots are taken
    // under it.
    pthread_mutex_t g_site_mutex = PTHREAD_MUTEX_INITIALIZER;

    // A site profile copied out of site_settings. Remote handlers run without
    // the request mutex, so they must never hold a reference into the map (a
    // concurrent /__local__/server could rewrite the entry mid-operation).
    struct SiteSnapshot
    {
        bool found = false;
        std::string name;
        RemoteSettings settings = {};
    };

    // Resolves a site name (empty -> web_last_site, the web UI's own
    // selection, independent of the native UI's last_site) and copies its
    // profile under g_site_mutex. found is false for unknown sites; the
    // caller answers Failed(200, "Unknown site").
    SiteSnapshot SnapshotSite(const char *site)
    {
        SiteSnapshot snapshot;

        pthread_mutex_lock(&g_site_mutex);
        snapshot.name = (site != nullptr && site[0] != '\0') ? std::string(site) : std::string(web_last_site);
        std::map<std::string, RemoteSettings>::const_iterator it = site_settings.find(snapshot.name);
        if (it != site_settings.end())
        {
            snapshot.settings = it->second;
            snapshot.found = true;
        }
        pthread_mutex_unlock(&g_site_mutex);

        return snapshot;
    }

    // Serializes the shared pkg_info staging slot (TMP_SFO_PATH /
    // TMP_ICON_PATH): local and remote /pkg_info extract into it and
    // /pkg_icon serves it, while the remote handlers run outside the request
    // mutex (plan §5.4). PS4 has the same single-slot limitation.
    pthread_mutex_t g_pkg_tmp_mutex = PTHREAD_MUTEX_INITIALIZER;

    // Streaming multipart/form-data parser state for /__local__/upload (plan
    // §4.2). libmicrohttpd feeds the body chunk by chunk; the file part is
    // written straight to `fd`, so only a delimiter-sized carry buffer (`buf`)
    // is ever held in memory and the body size is unbounded. The UI sends the
    // fields before the file part, so the destination and chunk number are
    // known when the output file is opened.
    struct UploadParser
    {
        std::string dash; // "--" + boundary: the first boundary
        std::string sep;  // "\r\n" + dash: part separator

        // Fields (parsed before the file part arrives).
        std::string destination;
        bool have_destination = false;
        uint64_t chunk_size = 0;
        uint64_t chunk_number = 0;
        std::string filename; // validated single path component

        // Carry buffer and the part being parsed.
        std::string buf;
        std::string field_name;
        std::string field_value;

        // Output file; -1 until the file part opens it.
        int fd = -1;

        enum State { PREAMBLE, AFTER_SEP, HEADERS, FIELD, BODY } state = PREAMBLE;

        bool done = false;         // final delimiter seen; drain the rest
        bool saw_file_part = false;
        bool discard = false;      // duplicate file part: drop its bytes

        // Outcome, evaluated by HandleUploadFinal.
        bool parse_error = false;
        std::string error;         // BadRequest message when parse_error
        bool misaligned = false;   // resume chunk does not match the file
        bool open_failed = false;
        bool write_failed = false;
    };

    // Per-request state for a POST: JSON bodies accumulate in `body`, while
    // the upload route streams through `upload` instead. Freed in
    // RequestCompleted(), which also closes an upload file left open by an
    // aborted request (the partial file stays on disk for the resume path).
    struct RequestState
    {
        std::string body;
        UploadParser upload;

        ~RequestState()
        {
            if (upload.fd >= 0)
                FS::Close(upload.fd);
        }
    };

    // Max size of api body.
    const size_t kMaxBodySize = 2 * 1024 * 1024;

    // Per-request state for a streamed file. The reader callback runs on
    // libmicrohttpd's worker thread against its own fd (the request mutex is
    // NOT held across a stream); the free callback closes it — and removes a
    // temporary file — when the response is done.
    struct DownloadState
    {
        int fd;
        uint64_t base;         // file offset that reader pos 0 maps to
        std::string temp_path; // non-empty: delete after streaming
    };

    // IO block for streamed responses; MHD allocates this per response.
    const size_t kDownloadBlockSize = 256 * 1024;

    // Collects repeated ?items= values; MHD_lookup_connection_value only
    // returns the first one.
    struct ItemCollector
    {
        std::vector<std::string> items;
    };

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

    // JSON response with an extra header — login/logout attach the session
    // cookie, which SendJson cannot express.
    enum MHD_Result SendJsonWithHeader(struct MHD_Connection *connection,
                                       unsigned int status,
                                       const char *json,
                                       const char *header,
                                       const char *value)
    {
        struct MHD_Response *response = MHD_create_response_from_buffer(
            strlen(json), (void *)json, MHD_RESPMEM_MUST_COPY);
        if (response == nullptr)
            return MHD_NO;

        MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, "application/json");
        MHD_add_response_header(response, MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, "*");
        MHD_add_response_header(response, header, value);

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

    // ---------- web UI auth (web password) ----------
    // The password is stored encrypted in config.ini and kept here in plaintext
    // for comparison, the way site passwords live in site_settings. Sessions
    // are in-memory tokens handed out by POST /__local__/login: they die with
    // the process, and any password change clears them all. g_auth_mutex
    // serializes every access — request callbacks run on libmicrohttpd's poll
    // threads, and the password is only ever mutated by the settings handler.
    std::string g_web_password;
    std::set<std::string> g_web_sessions;
    pthread_mutex_t g_auth_mutex = PTHREAD_MUTEX_INITIALIZER;
    bool g_web_password_loaded = false;

    const char kSessionCookieName[] = "ezremote_session";
    // The cookie outlives browser restarts, but the token it carries is
    // meaningless once the server restarts, so 30 days is plenty.
    const int kSessionCookieMaxAge = 30 * 24 * 3600;

    // Seeds the runtime password from config.ini, once.
    void LoadWebPassword()
    {
        pthread_mutex_lock(&g_auth_mutex);
        if (!g_web_password_loaded)
        {
            g_web_password = CONFIG::GetWebPassword();
            g_web_password_loaded = true;
        }
        pthread_mutex_unlock(&g_auth_mutex);
    }

    std::string NewSessionToken()
    {
        unsigned char raw[16];
        if (RAND_bytes(raw, sizeof(raw)) != 1)
        {
            // Extremely unlikely; fall back to a time-seeded value.
            srand((unsigned int)time(nullptr));
            for (size_t i = 0; i < sizeof(raw); i++)
                raw[i] = (unsigned char)(rand() & 0xff);
        }
        static const char digits[] = "0123456789abcdef";
        std::string token(sizeof(raw) * 2, '0');
        for (size_t i = 0; i < sizeof(raw); i++)
        {
            token[i * 2] = digits[raw[i] >> 4];
            token[i * 2 + 1] = digits[raw[i] & 0x0f];
        }
        return token;
    }

    // Pulls the session token out of a Cookie header ("a=1; ezremote_session=x").
    std::string SessionTokenFromCookie(const char *cookie_header)
    {
        if (cookie_header == nullptr)
            return std::string();
        std::string cookies(cookie_header);
        size_t pos = 0;
        while (pos < cookies.size())
        {
            size_t semi = cookies.find(';', pos);
            size_t end = (semi == std::string::npos) ? cookies.size() : semi;
            std::string part = cookies.substr(pos, end - pos);
            size_t start = part.find_first_not_of(" \t");
            if (start != std::string::npos)
            {
                size_t stop = part.find_last_not_of(" \t");
                part = part.substr(start, stop - start + 1);
                size_t eq = part.find('=');
                if (eq != std::string::npos && part.compare(0, eq, kSessionCookieName) == 0)
                    return part.substr(eq + 1);
            }
            if (semi == std::string::npos)
                break;
            pos = semi + 1;
        }
        return std::string();
    }

    std::string SessionCookieValue(const std::string &token, int max_age)
    {
        char age[32];
        snprintf(age, sizeof(age), "%d", max_age);
        return std::string(kSessionCookieName) + "=" + token +
               "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" + age;
    }

    // True when a request may proceed: no password is set, or the request
    // carries a session cookie from a successful login.
    bool WebRequestAuthorized(struct MHD_Connection *connection)
    {
        LoadWebPassword();
        std::string token = SessionTokenFromCookie(
            MHD_lookup_connection_value(connection, MHD_HEADER_KIND, "Cookie"));
        pthread_mutex_lock(&g_auth_mutex);
        bool authorized = g_web_password.empty() || g_web_sessions.count(token) > 0;
        pthread_mutex_unlock(&g_auth_mutex);
        return authorized;
    }

    enum MHD_Result Unauthorized(struct MHD_Connection *connection)
    {
        return SendText(connection, MHD_HTTP_UNAUTHORIZED, "Unauthorized", "text/plain");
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

    // GET query parameter (e.g. ?id=...), empty string when absent. Only
    // valid inside the request callback, before the response is queued.
    std::string GetQueryParam(struct MHD_Connection *connection, const char *name)
    {
        const char *value = MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, name);
        return value != nullptr ? std::string(value) : std::string();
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

        // Web-initiated delete: registered like the native one so both UIs
        // see it and can cancel it; the RmRecursive walks poll Stopped().
        Activities::Guard activity(ACTIVITY_DELETE, STR_DELETING, ACTIVITY_WEB);

        std::string failed_items;
        const size_t len = json_object_array_length(items);
        for (size_t i = 0; i < len; i++)
        {
            const char *item = json_object_get_string(json_object_array_get_idx(items, i));
            if (item == nullptr)
                continue;
            Activities::Item(activity.id, item);
            const int ret = FS::RmRecursive(item);
            if (ret <= 0)
                failed_items += std::string(item) + ",";
        }

        if (Activities::Stopped())
            Activities::Finish(activity.id, ACTIVITY_CANCELLED);
        else if (!failed_items.empty())
            Activities::Finish(activity.id, ACTIVITY_PARTIAL);
        else
            Activities::Finish(activity.id, ACTIVITY_DONE);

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

        // Web-initiated copy/move: visible in both UIs and cancellable from
        // either; the tree walkers poll Activities::Stopped() per file.
        Activities::Guard activity(is_move ? ACTIVITY_MOVE : ACTIVITY_COPY,
                                   is_move ? STR_MOVING : STR_COPYING, ACTIVITY_WEB);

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

            Activities::Item(activity.id, item);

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

        if (Activities::Stopped())
            Activities::Finish(activity.id, ACTIVITY_CANCELLED);
        else if (!failed_items.empty())
            Activities::Finish(activity.id, ACTIVITY_PARTIAL);
        else
            Activities::Finish(activity.id, ACTIVITY_DONE);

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

    // ---------- web auth (web password) ----------
    // The sign-in screen polls /auth; login/logout manage session cookies.

    // GET /__local__/auth — whether a web password is set and whether the
    // caller's session cookie is still valid. The sign-in screen polls this.
    enum MHD_Result HandleAuth(struct MHD_Connection *connection)
    {
        LoadWebPassword();
        std::string token = SessionTokenFromCookie(
            MHD_lookup_connection_value(connection, MHD_HEADER_KIND, "Cookie"));

        pthread_mutex_lock(&g_auth_mutex);
        bool required = !g_web_password.empty();
        bool authenticated = !required || g_web_sessions.count(token) > 0;
        pthread_mutex_unlock(&g_auth_mutex);

        json_object *result = json_object_new_object();
        json_object_object_add(result, "required", json_object_new_boolean(required ? 1 : 0));
        json_object_object_add(result, "authenticated", json_object_new_boolean(authenticated ? 1 : 0));
        // The sign-in screen (if it ever shows) needs the console language.
        json_object_object_add(result, "language", json_object_new_string(language));
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__local__/login — {password}. On success hands out a session
    // cookie. A wrong password answers 200 with a failed envelope so the
    // sign-in screen shows the message; a 401 here would trip the client's
    // session-expired handler and mask it as "Session expired".
    enum MHD_Result HandleLogin(struct MHD_Connection *connection, json_object *body)
    {
        LoadWebPassword();
        const char *password = JsonStr(body, "password");
        if (password == nullptr)
            return BadRequest(connection, "Missing password");

        std::string cookie;
        pthread_mutex_lock(&g_auth_mutex);
        if (g_web_password.empty())
        {
            // Nothing configured to authenticate against.
            pthread_mutex_unlock(&g_auth_mutex);
            return Success(connection);
        }
        if (g_web_password != password)
        {
            pthread_mutex_unlock(&g_auth_mutex);
            return Failed(connection, MHD_HTTP_OK, "Wrong password");
        }
        std::string token = NewSessionToken();
        g_web_sessions.insert(token);
        cookie = SessionCookieValue(token, kSessionCookieMaxAge);
        pthread_mutex_unlock(&g_auth_mutex);

        return SendJsonWithHeader(connection, MHD_HTTP_OK,
                                  "{ \"result\": { \"success\": true, \"error\": null } }",
                                  "Set-Cookie", cookie.c_str());
    }

    // POST /__local__/logout — drops the caller's session and expires its
    // cookie so the browser stops sending it.
    enum MHD_Result HandleLogout(struct MHD_Connection *connection)
    {
        LoadWebPassword();
        std::string token = SessionTokenFromCookie(
            MHD_lookup_connection_value(connection, MHD_HEADER_KIND, "Cookie"));
        if (!token.empty())
        {
            pthread_mutex_lock(&g_auth_mutex);
            g_web_sessions.erase(token);
            pthread_mutex_unlock(&g_auth_mutex);
        }
        return SendJsonWithHeader(connection, MHD_HTTP_OK,
                                  "{ \"result\": { \"success\": true, \"error\": null } }",
                                  "Set-Cookie", SessionCookieValue("", 0).c_str());
    }

    // ---------- web transfer tracker (REMOTE_ENDPOINTS_PLAN R0) ----------
    // Progress records for cross-pane copies: /__remote__/copy_from_local (R3)
    // starts a job on a worker thread, returns an id and the UI polls
    // GET /__local__/transfer?id= every 400 ms until the state leaves
    // "running". M6's /__local__/copy_from_remote reuses the same table.
    struct WebTransfer
    {
        std::string name;
        uint64_t loaded = 0;
        uint64_t total = 0;
        int state = 0; // 0 running, 1 done, 2 failed, 3 cancelled
        std::string error;
        // Tracker id UpdateTransfer also feeds; 0 = not tied to an activity.
        uint64_t activity_id = 0;
    };

    pthread_mutex_t g_transfer_mutex = PTHREAD_MUTEX_INITIALIZER;
    std::map<std::string, WebTransfer> g_transfers;
    unsigned long g_transfer_seq = 0; // guarded by g_transfer_mutex

    // Registers a new running job and returns its id. Keeps the table bounded
    // by dropping finished jobs once more than 32 have piled up; the newest
    // finished job is kept so a poll right after registering never races its
    // own entry away.
    std::string NewTransferId()
    {
        pthread_mutex_lock(&g_transfer_mutex);
        g_transfer_seq++;
        char id_buf[64];
        snprintf(id_buf, sizeof(id_buf), "%lu-%lu", (unsigned long)time(nullptr), g_transfer_seq);
        const std::string id(id_buf);
        g_transfers[id] = WebTransfer();

        if (g_transfers.size() > 32)
        {
            for (std::map<std::string, WebTransfer>::iterator it = g_transfers.begin(); it != g_transfers.end();)
            {
                if (it->second.state != 0 && it->first != id)
                    it = g_transfers.erase(it);
                else
                    ++it;
            }
        }
        pthread_mutex_unlock(&g_transfer_mutex);
        return id;
    }

    // Updates a job's progress; called from the worker thread running it.
    void UpdateTransfer(const std::string &id, uint64_t loaded, uint64_t total, const std::string &name)
    {
        pthread_mutex_lock(&g_transfer_mutex);
        std::map<std::string, WebTransfer>::iterator it = g_transfers.find(id);
        if (it != g_transfers.end())
        {
            it->second.loaded = loaded;
            it->second.total = total;
            if (!name.empty())
                it->second.name = name;
            // The same sample feeds the activity tracker, so both UIs see the
            // rate and progress of async jobs.
            if (it->second.activity_id != 0)
                Activities::Progress(it->second.activity_id, loaded, total);
        }
        pthread_mutex_unlock(&g_transfer_mutex);
    }

    // Marks a job finished: state 1 done, 2 failed, 3 cancelled (+ error text).
    void FinishTransfer(const std::string &id, int state, const std::string &error)
    {
        pthread_mutex_lock(&g_transfer_mutex);
        std::map<std::string, WebTransfer>::iterator it = g_transfers.find(id);
        if (it != g_transfers.end())
        {
            it->second.state = state;
            it->second.error = error;
        }
        pthread_mutex_unlock(&g_transfer_mutex);
    }

    // Progress hook for parallel partitioned downloads: keeps the transfer
    // (and the activity UpdateTransfer feeds) moving as the pieces land.
    struct ParallelTransferProgress
    {
        std::string id;
        uint64_t base;
        uint64_t total;
    };

    void ParallelTransferProgressFn(void *arg, uint64_t landed)
    {
        ParallelTransferProgress *progress = static_cast<ParallelTransferProgress *>(arg);
        UpdateTransfer(progress->id, progress->base + landed, progress->total, "");
    }

    // GET /__local__/transfer?id= — one job's progress as top-level JSON
    // (like PS4: {id, name, loaded, total, state, error}, not result-wrapped).
    // Unknown ids answer the PS4 "Unknown transfer" failure.
    enum MHD_Result HandleTransfer(struct MHD_Connection *connection)
    {
        const std::string id = GetQueryParam(connection, "id");

        pthread_mutex_lock(&g_transfer_mutex);
        std::map<std::string, WebTransfer>::const_iterator it = g_transfers.find(id);
        if (it == g_transfers.end())
        {
            pthread_mutex_unlock(&g_transfer_mutex);
            return Failed(connection, MHD_HTTP_OK, "Unknown transfer");
        }

        json_object *result = json_object_new_object();
        json_object_object_add(result, "id", json_object_new_string(id.c_str()));
        json_object_object_add(result, "name", json_object_new_string(it->second.name.c_str()));
        json_object_object_add(result, "loaded", json_object_new_int64((int64_t)it->second.loaded));
        json_object_object_add(result, "total", json_object_new_int64((int64_t)it->second.total));
        json_object_object_add(result, "state", json_object_new_int(it->second.state));
        json_object_object_add(result, "error", json_object_new_string(it->second.error.c_str()));
        pthread_mutex_unlock(&g_transfer_mutex);

        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // ---------- activities (Phase 4): tracker view for the web UI ----------
    // The native dialog and the browser read the same tracker; the frontend's
    // Activity interface (web/src/api/client.ts) is the contract reference.

    // GET /__local__/activities — bare JSON array (the UI reads it directly).
    // json-c 0.11 has no uint64 constructors; int64 covers every realistic
    // byte count exactly in JS doubles.
    enum MHD_Result HandleActivities(struct MHD_Connection *connection)
    {
        std::vector<Activity> list = Activities::Snapshot();
        const uint64_t now = Util::GetTick();

        json_object *result = json_object_new_array();
        for (size_t i = 0; i < list.size(); i++)
        {
            json_object *item = json_object_new_object();
            json_object_object_add(item, "id", json_object_new_int64((int64_t)list[i].id));
            // Numeric kind/state/origin: stable across languages; each UI maps
            // them to its own translated labels. The *Name fields stay for
            // logs and debugging.
            json_object_object_add(item, "kind", json_object_new_int(list[i].kind));
            json_object_object_add(item, "kindName", json_object_new_string(Activities::KindName(list[i].kind)));
            json_object_object_add(item, "state", json_object_new_int(list[i].state));
            json_object_object_add(item, "stateName", json_object_new_string(Activities::StateName(list[i].state)));
            json_object_object_add(item, "label", json_object_new_string(list[i].label.c_str()));
            json_object_object_add(item, "item", json_object_new_string(list[i].item.c_str()));
            // Transient retry/resume notice for the current item.
            json_object_object_add(item, "message", json_object_new_string(list[i].message.c_str()));
            json_object_object_add(item, "done", json_object_new_int64((int64_t)list[i].done));
            json_object_object_add(item, "total", json_object_new_int64((int64_t)list[i].total));
            // Smoothed bytes/sec; the web UI renders it as MB/s.
            json_object_object_add(item, "speed", json_object_new_int64((int64_t)list[i].speed));
            json_object_object_add(item, "elapsed",
                                   json_object_new_int64((int64_t)(((list[i].finished > 0 ? list[i].finished : now) -
                                                                    list[i].started) / 1000000)));
            json_object_object_add(item, "origin", json_object_new_int(list[i].origin));
            // False while a phase cannot be interrupted (install hand-off).
            json_object_object_add(item, "cancellable", json_object_new_boolean(list[i].cancellable));
            // True once the user asked to stop but the worker has not noticed.
            json_object_object_add(item, "cancelRequested", json_object_new_boolean(list[i].cancel));
            // How far the job got, for "cancelled at 3 of 5".
            json_object_object_add(item, "itemsDone", json_object_new_int((int32_t)list[i].items_done));
            json_object_object_add(item, "itemsTotal", json_object_new_int((int32_t)list[i].items_total));
            json_object_object_add(item, "originName", json_object_new_string(Activities::OriginName(list[i].origin)));
            json_object_array_add(result, item);
        }

        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__local__/activities/cancel — {id}. Workers poll
    // Activities::Stopped() inside their transfer loops, so cancelling from
    // the browser stops native threads too, and vice versa.
    enum MHD_Result HandleActivitiesCancel(struct MHD_Connection *connection, json_object *body)
    {
        json_object *jid = JsonGet(body, "id");
        if (jid == nullptr)
            return BadRequest(connection, "Required id parameter missing");

        const bool cancelled = Activities::Cancel((uint64_t)json_object_get_int64(jid));

        json_object *result = json_object_new_object();
        json_object_object_add(result, "success", json_object_new_boolean(cancelled));
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__local__/activities/clear — drops finished entries.
    enum MHD_Result HandleActivitiesClear(struct MHD_Connection *connection)
    {
        const int removed = Activities::ClearFinished();

        json_object *result = json_object_new_object();
        json_object_object_add(result, "removed", json_object_new_int(removed));
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // ---------- /__local__/ M2: language, settings, sites, favorites (§4.1) ----------

    // GET /__local__/lang — the console's current language.
    enum MHD_Result HandleLang(struct MHD_Connection *connection)
    {
        json_object *result = json_object_new_object();
        json_object_object_add(result, "language", json_object_new_string(language));
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // GET /__local__/settings — the UI's Settings object. Fields that exist
    // only on PS4 (debrid, background downloads, headless) are reported
    // off/zero; PS3 has no equivalent. The activity dialog preference and the
    // web password are real.
    enum MHD_Result HandleGetSettings(struct MHD_Connection *connection)
    {
        json_object *result = json_object_new_object();

        json_object *languages = json_object_new_array();
        for (size_t i = 0; i < langs.size(); i++)
            json_object_array_add(languages, json_object_new_string(langs[i].c_str()));

        json_object_object_add(result, "language", json_object_new_string(language));
        json_object_object_add(result, "languages", languages);
        json_object_object_add(result, "autoDeleteTmpPkg", json_object_new_boolean(0));
        json_object_object_add(result, "showHiddenFiles", json_object_new_boolean(show_hidden_files));
        json_object_object_add(result, "tempFolder", json_object_new_string(temp_folder));
        json_object_object_add(result, "enableBackgroundDownload", json_object_new_boolean(0));
        json_object_object_add(result, "showActivityDialog", json_object_new_boolean(show_activity_dialog));
        json_object_object_add(result, "minimumBackgroundFileSize", json_object_new_int64(0));
        // Resume size is stored per site on PS3; report the web-selected
        // site's value.
        int64_t web_resume_file_size = DEFAULT_RESUME_FILE_SIZE;
        pthread_mutex_lock(&g_site_mutex);
        std::map<std::string, RemoteSettings>::const_iterator web_site = site_settings.find(std::string(web_last_site));
        if (web_site != site_settings.end())
            web_resume_file_size = web_site->second.resume_file_size;
        pthread_mutex_unlock(&g_site_mutex);
        json_object_object_add(result, "resumeFileSize", json_object_new_int64(web_resume_file_size));
        json_object_object_add(result, "headlessMode", json_object_new_boolean(0));
        json_object_object_add(result, "httpServerPort", json_object_new_int(http_server_port));
        json_object_object_add(result, "compressedFilePath", json_object_new_string(compressed_file_path));
        json_object_object_add(result, "hasAllDebridKey", json_object_new_boolean(0));
        LoadWebPassword();
        pthread_mutex_lock(&g_auth_mutex);
        bool has_web_password = !g_web_password.empty();
        pthread_mutex_unlock(&g_auth_mutex);
        json_object_object_add(result, "hasWebPassword", json_object_new_boolean(has_web_password ? 1 : 0));
        json_object_object_add(result, "webSessionTimeout", json_object_new_int(0));
        json_object_object_add(result, "hasRealDebridKey", json_object_new_boolean(0));

        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__local__/settings — applies the fields PS3 has and persists them.
    // PS4-only fields (debrid keys, headless, background downloads, session
    // timeout, server port) are ignored.
    enum MHD_Result HandleSaveSettings(struct MHD_Connection *connection, json_object *body)
    {
        const char *text = JsonStr(body, "language");
        if (text != nullptr)
            snprintf(language, sizeof(language), "%s", text);

        text = JsonStr(body, "tempFolder");
        if (text != nullptr && text[0] == '/')
            snprintf(temp_folder, sizeof(temp_folder), "%s", text);

        text = JsonStr(body, "compressedFilePath");
        if (text != nullptr && text[0] == '/')
            snprintf(compressed_file_path, sizeof(compressed_file_path), "%s", text);

        if (JsonGet(body, "showHiddenFiles") != nullptr)
            show_hidden_files = JsonBool(body, "showHiddenFiles");

        // Persisted by the SaveGlobalConfig call below; the native settings
        // dialog reads the same global.
        if (JsonGet(body, "showActivityDialog") != nullptr)
            show_activity_dialog = JsonBool(body, "showActivityDialog");

        json_object *num_obj = JsonGet(body, "resumeFileSize");
        if (num_obj != nullptr)
        {
            const int64_t size = json_object_get_int64(num_obj);
            pthread_mutex_lock(&g_site_mutex);
            std::map<std::string, RemoteSettings>::iterator web_site = site_settings.find(std::string(web_last_site));
            if (web_site != site_settings.end())
                web_site->second.resume_file_size = size < 0 ? DEFAULT_RESUME_FILE_SIZE : (int)size;
            pthread_mutex_unlock(&g_site_mutex);
        }

        // An explicit empty string clears the password; omitting the field
        // keeps the stored one. Any change invalidates every session, this
        // one included — the UI reloads and signs in again.
        if (JsonGet(body, "webPassword") != nullptr)
        {
            const char *password = JsonStr(body, "webPassword");
            std::string next = (password != nullptr) ? password : "";
            LoadWebPassword();
            pthread_mutex_lock(&g_auth_mutex);
            g_web_password = next;
            g_web_sessions.clear();
            pthread_mutex_unlock(&g_auth_mutex);
            CONFIG::SetWebPassword(next);
        }

        CONFIG::SaveGlobalConfig();
        CONFIG::SaveSiteConfig(std::string(web_last_site));
        return Success(connection);
    }

    // GET /__local__/servers — every site profile plus the web-selected site.
    enum MHD_Result HandleServers(struct MHD_Connection *connection)
    {
        json_object *list = json_object_new_array();

        for (size_t i = 0; i < sites.size(); i++)
        {
            RemoteSettings &setting = site_settings[sites[i]];
            json_object *item = json_object_new_object();

            json_object_object_add(item, "name", json_object_new_string(sites[i].c_str()));
            json_object_object_add(item, "server", json_object_new_string(setting.server));
            json_object_object_add(item, "username", json_object_new_string(setting.username));
            json_object_object_add(item, "hasPassword", json_object_new_boolean(strlen(setting.password) > 0));
            json_object_object_add(item, "type", json_object_new_int((int)setting.type));
            json_object_object_add(item, "httpServerType", json_object_new_string(setting.http_server_type));
            json_object_object_add(item, "defaultDirectory", json_object_new_string(setting.default_directory));
            // RPI / disk cache are PS4-only streaming features; PS3 profiles
            // never enable them.
            json_object_object_add(item, "enableRpi", json_object_new_boolean(0));
            json_object_object_add(item, "enableDiskCache", json_object_new_boolean(0));
            json_object_object_add(item, "transferRetries", json_object_new_int(setting.transfer_retries));
            json_object_object_add(item, "parallelDownloadThreads", json_object_new_int(setting.parallel_download_threads));

            // Same probe as the PS4 server: CreateRemoteClient only constructs
            // the client (no connection), so this is cheap. Sites without a
            // server URL report no supported actions.
            uint32_t capabilities = 0;
            if (strlen(setting.server) > 0)
            {
                RemoteClient *probe = Actions::CreateRemoteClient(&setting);
                if (probe != nullptr)
                {
                    capabilities = probe->SupportedActions();
                    delete probe;
                }
            }
            json_object_object_add(item, "supportedActions", json_object_new_int64((int64_t)capabilities));
            json_object_array_add(list, item);
        }

        // Order matches the ClientType enum (clients/remote_client.h); the UI
        // indexes this array by the profile's numeric type.
        json_object *types = json_object_new_array();
        json_object_array_add(types, json_object_new_string("FTP"));
        json_object_array_add(types, json_object_new_string("SFTP"));
        json_object_array_add(types, json_object_new_string("SMB"));
        json_object_array_add(types, json_object_new_string("WebDAV"));
        json_object_array_add(types, json_object_new_string("HTTP server"));
        json_object_array_add(types, json_object_new_string("Google Drive"));
        json_object_array_add(types, json_object_new_string("NFS"));

        json_object *http_types = json_object_new_array();
        for (size_t i = 0; i < http_servers.size(); i++)
            json_object_array_add(http_types, json_object_new_string(http_servers[i].c_str()));

        pthread_mutex_lock(&g_site_mutex);
        std::string active_site = web_last_site;
        pthread_mutex_unlock(&g_site_mutex);
        json_object *result = json_object_new_object();
        json_object_object_add(result, "active", json_object_new_string(active_site.c_str()));
        json_object_object_add(result, "sites", list);
        json_object_object_add(result, "clientTypes", types);
        json_object_object_add(result, "httpServerTypes", http_types);
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__local__/server — upserts a site profile. Omitted fields keep
    // their stored values; an empty password clears the stored one.
    enum MHD_Result HandleSaveServer(struct MHD_Connection *connection, json_object *body)
    {
        const char *name = JsonStr(body, "name");
        if (name == nullptr)
            return BadRequest(connection, "Unknown site");

        pthread_mutex_lock(&g_site_mutex);
        if (site_settings.find(name) == site_settings.end())
        {
            pthread_mutex_unlock(&g_site_mutex);
            return BadRequest(connection, "Unknown site");
        }

        RemoteSettings &setting = site_settings[name];

        const char *server = JsonStr(body, "server");
        if (server != nullptr)
            snprintf(setting.server, sizeof(setting.server), "%s", server);

        const char *username = JsonStr(body, "username");
        if (username != nullptr)
            snprintf(setting.username, sizeof(setting.username), "%s", username);

        json_object *password_obj = JsonGet(body, "password");
        if (password_obj != nullptr)
        {
            const char *password = json_object_get_string(password_obj);
            snprintf(setting.password, sizeof(setting.password), "%s", password == nullptr ? "" : password);
        }

        const char *http_server_type = JsonStr(body, "httpServerType");
        if (http_server_type != nullptr)
            snprintf(setting.http_server_type, sizeof(setting.http_server_type), "%s", http_server_type);

        const char *default_directory = JsonStr(body, "defaultDirectory");
        if (default_directory != nullptr && default_directory[0] == '/')
            snprintf(setting.default_directory, sizeof(setting.default_directory), "%s", default_directory);

        // enableRpi / enableDiskCache have no PS3 equivalent; ignored.

        json_object *num_obj = JsonGet(body, "transferRetries");
        if (num_obj != nullptr)
        {
            const int retries = json_object_get_int(num_obj);
            setting.transfer_retries = retries < 0 ? 0 : (retries > 20 ? 20 : retries);
        }

        num_obj = JsonGet(body, "parallelDownloadThreads");
        if (num_obj != nullptr)
        {
            const int threads = json_object_get_int(num_obj);
            setting.parallel_download_threads =
                threads < 1 ? 1 : (threads > MAX_PARALLEL_DOWNLOAD_THREADS ? MAX_PARALLEL_DOWNLOAD_THREADS : threads);
        }

        CONFIG::SetClientType(&setting);
        pthread_mutex_unlock(&g_site_mutex);

        CONFIG::SaveSiteConfig(name);
        return Success(connection);
    }

    // POST /__local__/server/select — selects the web UI's own site. The
    // native UI keeps last_site, its settings pointer and browse directory, so
    // the two sides can browse different sites at the same time.
    enum MHD_Result HandleSelectServer(struct MHD_Connection *connection, json_object *body)
    {
        const char *name = JsonStr(body, "name");
        if (name == nullptr)
            return BadRequest(connection, "Unknown site");

        pthread_mutex_lock(&g_site_mutex);
        if (site_settings.find(name) == site_settings.end())
        {
            pthread_mutex_unlock(&g_site_mutex);
            return BadRequest(connection, "Unknown site");
        }

        snprintf(web_last_site, sizeof(web_last_site), "%s", name);
        pthread_mutex_unlock(&g_site_mutex);

        CONFIG::SaveWebSite(name);
        return Success(connection);
    }

    // GET /__local__/favorites — saved package URLs (config.ini storage).
    enum MHD_Result HandleFavorites(struct MHD_Connection *connection)
    {
        json_object *list = json_object_new_array();

        for (int i = 0; i < MAX_FAVORITE_URLS; i++)
        {
            if (strlen(favorite_urls[i]) == 0)
                continue;

            json_object *item = json_object_new_object();
            json_object_object_add(item, "index", json_object_new_int(i));
            json_object_object_add(item, "url", json_object_new_string(favorite_urls[i]));
            json_object_array_add(list, item);
        }

        json_object *result = json_object_new_object();
        json_object_object_add(result, "favorites", list);
        json_object_object_add(result, "capacity", json_object_new_int(MAX_FAVORITE_URLS));
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__local__/favorites/save — stores a URL. Without a usable index it
    // takes the first free slot; returns the slot it landed in.
    enum MHD_Result HandleSaveFavorite(struct MHD_Connection *connection, json_object *body)
    {
        const char *url = JsonStr(body, "url");
        if (url == nullptr || url[0] == '\0')
            return BadRequest(connection, "Required url parameter missing");

        int index = -1;
        json_object *index_obj = JsonGet(body, "index");
        if (index_obj != nullptr)
            index = json_object_get_int(index_obj);

        if (index < 0 || index >= MAX_FAVORITE_URLS)
        {
            index = -1;
            for (int i = 0; i < MAX_FAVORITE_URLS; i++)
            {
                if (strlen(favorite_urls[i]) == 0)
                {
                    index = i;
                    break;
                }
            }
        }

        if (index < 0)
            return Failed(connection, MHD_HTTP_OK, "All favourite slots are in use");

        snprintf(favorite_urls[index], sizeof(favorite_urls[index]), "%s", url);
        CONFIG::SaveFavoriteUrl(index, favorite_urls[index]);

        json_object *result = json_object_new_object();
        json_object_object_add(result, "index", json_object_new_int(index));
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__local__/favorites/remove — clears one slot.
    enum MHD_Result HandleRemoveFavorite(struct MHD_Connection *connection, json_object *body)
    {
        json_object *index_obj = JsonGet(body, "index");
        const int index = index_obj != nullptr ? json_object_get_int(index_obj) : -1;

        if (index < 0 || index >= MAX_FAVORITE_URLS)
            return BadRequest(connection, "Unknown favourite");

        favorite_urls[index][0] = '\0';
        CONFIG::SaveFavoriteUrl(index, favorite_urls[index]);
        return Success(connection);
    }

    // ---------- /__local__/ M3: streaming downloads (§4.2) ----------

    void FreeDownloadState(DownloadState *state)
    {
        FS::Close(state->fd);
        if (!state->temp_path.empty())
            FS::Rm(state->temp_path.c_str());
        delete state;
    }

    // MHD contract: return the bytes written, or the END_* constants — 0 is
    // NOT allowed in internal polling mode (it would busy-wait). The daemon
    // always passes an exact size, so MHD stops at `size` bytes and the
    // END_OF_STREAM path only triggers if the file shrank mid-stream.
    ssize_t DownloadReader(void *cls, uint64_t pos, char *buf, size_t max)
    {
        DownloadState *state = static_cast<DownloadState *>(cls);
        // Seek on every call: a Range request starts the stream at an
        // arbitrary offset, and MHD may replay reads after an error.
        if (FS::Seek(state->fd, state->base + pos) < 0)
            return MHD_CONTENT_READER_END_WITH_ERROR;
        const int n = FS::Read(state->fd, buf, (uint32_t)max);
        if (n < 0)
            return MHD_CONTENT_READER_END_WITH_ERROR;
        if (n == 0)
            return MHD_CONTENT_READER_END_OF_STREAM;
        return (ssize_t)n;
    }

    void DownloadFree(void *cls)
    {
        FreeDownloadState(static_cast<DownloadState *>(cls));
    }

    // Parses a single "bytes=" range into inclusive [start, end] (end clamped
    // to the file). Returns false when there is no usable range, in which
    // case the whole body is sent. MHD leaves range interpretation to the
    // application (see the microhttpd.h header comment).
    bool ParseRange(const char *header, uint64_t size, uint64_t &start, uint64_t &end)
    {
        if (header == nullptr || size == 0)
            return false;

        std::string spec(header);
        if (spec.compare(0, 6, "bytes=") != 0)
            return false;
        spec = spec.substr(6);
        if (spec.find(',') != std::string::npos)
            return false; // multi-range: send the whole file

        const size_t dash = spec.find('-');
        if (dash == std::string::npos)
            return false;

        const std::string first = spec.substr(0, dash);
        const std::string last = spec.substr(dash + 1);

        if (first.empty())
        {
            // Suffix range: the last N bytes.
            if (last.empty())
                return false;
            const uint64_t n = strtoull(last.c_str(), nullptr, 10);
            if (n == 0)
                return false;
            start = (n >= size) ? 0 : size - n;
            end = size - 1;
            return true;
        }

        start = strtoull(first.c_str(), nullptr, 10);
        if (last.empty())
            end = size - 1;
        else
        {
            end = strtoull(last.c_str(), nullptr, 10);
            if (end >= size)
                end = size - 1;
        }
        // start >= size is a valid parse; the caller answers 416 for it.
        return true;
    }

    // 416 response for an unsatisfiable Range request: Content-Range: bytes
    // */size tells the client the real extent of the resource.
    enum MHD_Result SendRangeNotSatisfiable(struct MHD_Connection *connection, uint64_t size)
    {
        char range_buf[96];
        snprintf(range_buf, sizeof(range_buf), "bytes */%llu", (unsigned long long)size);
        struct MHD_Response *response = MHD_create_response_from_buffer(0, (void *)"", MHD_RESPMEM_PERSISTENT);
        if (response == nullptr)
            return SendText(connection, MHD_HTTP_INTERNAL_SERVER_ERROR, "Internal Server Error", "text/plain");
        MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_RANGE, range_buf);
        MHD_add_response_header(response, MHD_HTTP_HEADER_ACCEPT_RANGES, "bytes");
        const enum MHD_Result ret = MHD_queue_response(connection, MHD_HTTP_RANGE_NOT_SATISFIABLE, response);
        MHD_destroy_response(response);
        return ret;
    }

    // Queues a streamed response with the shared download headers. `state` is
    // handed to `reader`/`free_cb` and lives until MHD is done with the body;
    // on failure the state is freed here.
    enum MHD_Result QueueDownload(struct MHD_Connection *connection,
                                  void *state,
                                  MHD_ContentReaderCallback reader,
                                  MHD_ContentReaderFreeCallback free_cb,
                                  uint64_t body_size,
                                  const std::string &filename,
                                  unsigned int status,
                                  const std::string &content_range)
    {
        struct MHD_Response *response = MHD_create_response_from_callback(
            body_size, kDownloadBlockSize, reader, state, free_cb);
        if (response == nullptr)
        {
            free_cb(state);
            return SendText(connection, MHD_HTTP_INTERNAL_SERVER_ERROR, "Internal Server Error", "text/plain");
        }

        MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, "application/octet-stream");
        MHD_add_response_header(response, MHD_HTTP_HEADER_ACCEPT_RANGES, "bytes");
        const std::string disposition = "attachment; filename=\"" + filename + "\"";
        MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_DISPOSITION, disposition.c_str());
        if (!content_range.empty())
            MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_RANGE, content_range.c_str());
        MHD_add_response_header(response, MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, "*");

        const enum MHD_Result ret = MHD_queue_response(connection, status, response);
        MHD_destroy_response(response);
        return ret;
    }

    // GET /__local__/downloadFile?path= — streams one local file. A Range
    // request is answered with 206 so an interrupted download can resume.
    enum MHD_Result HandleDownloadFile(struct MHD_Connection *connection)
    {
        const std::string path = GetQueryParam(connection, "path");
        if (path.empty())
            return BadRequest(connection, "Failed to download");

        const int64_t size = FS::GetSize(path);
        const int fd = FS::OpenRead(path);
        if (size < 0 || fd < 0)
            return Failed(connection, MHD_HTTP_OK, "Failed to download");

        DownloadState *state = new DownloadState();
        state->fd = fd;
        state->base = 0;

        uint64_t body_size = static_cast<uint64_t>(size);
        unsigned int status = MHD_HTTP_OK;
        std::string content_range;

        uint64_t start = 0;
        uint64_t end = 0;
        const char *range_header = MHD_lookup_connection_value(connection, MHD_HEADER_KIND, MHD_HTTP_HEADER_RANGE);
        if (ParseRange(range_header, static_cast<uint64_t>(size), start, end))
        {
            if (start >= static_cast<uint64_t>(size))
            {
                // Unsatisfiable range.
                FreeDownloadState(state);
                return SendRangeNotSatisfiable(connection, static_cast<uint64_t>(size));
            }

            state->base = start;
            body_size = end - start + 1;
            status = MHD_HTTP_PARTIAL_CONTENT;
            char range_buf[96];
            snprintf(range_buf, sizeof(range_buf), "bytes %llu-%llu/%llu",
                     (unsigned long long)start, (unsigned long long)end, (unsigned long long)size);
            content_range = range_buf;
        }

        return QueueDownload(connection, state, &DownloadReader, &DownloadFree,
                             body_size, BaseName(path), status, content_range);
    }

    enum MHD_Result CollectItem(void *cls, enum MHD_ValueKind kind, const char *key, const char *value)
    {
        if (kind == MHD_GET_ARGUMENT_KIND && key != nullptr && value != nullptr && strcmp(key, "items") == 0)
            static_cast<ItemCollector *>(cls)->items.push_back(value);
        return MHD_YES;
    }

    // GET /__local__/downloadMultiple?items=…&toFilename= — zips the selected
    // files into a temp archive, streams it, then deletes it (plan §4.2:
    // temp-file-first; true streaming zip is much harder). PS3 has no
    // activity tracker yet, so there is no cancellation mid-zip.
    enum MHD_Result HandleDownloadMultiple(struct MHD_Connection *connection)
    {
        ItemCollector collector;
        MHD_get_connection_values(connection, MHD_GET_ARGUMENT_KIND, &CollectItem, &collector);
        const std::string to_filename = GetQueryParam(connection, "toFilename");

        if (collector.items.empty() || to_filename.empty())
            return Failed(connection, MHD_HTTP_OK, "Required items and toFilename parameter missing");

        // The name is appended to the archive folder; keep it inside it.
        if (to_filename.find('/') != std::string::npos || to_filename == "." || to_filename == "..")
            return BadRequest(connection, "Invalid toFilename");

        // The compressed-files setting may be unset (the M2 default is
        // empty); fall back to the temp folder, which always exists.
        std::string folder = compressed_file_path;
        if (folder.empty())
            folder = temp_folder;
        if (!FS::FolderExists(folder.c_str()))
            FS::MkDirs(folder.c_str());

        const std::string zip_path = TrimSlash(folder) + "/" + to_filename;

        // Start from a clean archive: zip_open with ZIP_CREATE keeps existing
        // entries when the file is already there.
        if (FS::FileExists(zip_path.c_str()))
            FS::Rm(zip_path.c_str());

        zip_t *zf = zip_open(zip_path.c_str(), ZIP_CREATE, NULL);
        if (zf == NULL)
            return Failed(connection, MHD_HTTP_OK, "Failed to create zip");

        for (size_t i = 0; i < collector.items.size(); i++)
        {
            const std::string &src = collector.items[i];
            const size_t slash_pos = src.find_last_of('/');
            const int ret = ZipUtil::ZipAddPath(zf, src, slash_pos != std::string::npos ? (int)(slash_pos + 1) : 1);
            if (ret <= 0)
            {
                zip_close(zf);
                FS::Rm(zip_path.c_str());
                return Failed(connection, MHD_HTTP_OK, "Failed to create zip file");
            }
        }
        zip_close(zf);

        const int64_t size = FS::GetSize(zip_path);
        const int fd = FS::OpenRead(zip_path);
        if (size < 0 || fd < 0)
        {
            FS::Rm(zip_path.c_str());
            return Failed(connection, MHD_HTTP_OK, "Failed to create zip file");
        }

        DownloadState *state = new DownloadState();
        state->fd = fd;
        state->base = 0;
        state->temp_path = zip_path; // deleted by DownloadFree after streaming
        return QueueDownload(connection, state, &DownloadReader, &DownloadFree,
                             static_cast<uint64_t>(size), to_filename, MHD_HTTP_OK, std::string());
    }

    // GET /__local__/uploadResumeSize?destination=&filename= — bytes already
    // on disk for a partial upload, so the UI can resume instead of restart.
    enum MHD_Result HandleUploadResumeSize(struct MHD_Connection *connection)
    {
        const std::string destination = GetQueryParam(connection, "destination");
        const std::string filename = GetQueryParam(connection, "filename");

        int64_t size = 0;
        if (!filename.empty())
        {
            const std::string file_path = destination + "/" + filename;
            if (FS::FileExists(file_path))
                size = FS::GetSize(file_path);
            if (size < 0)
                size = 0;
        }

        char body[64];
        snprintf(body, sizeof(body), "{ \"size\": %lld }", (long long)size);
        return SendJson(connection, MHD_HTTP_OK, body);
    }

    // ---------- /__local__/ M4: package & archive operations (plan §4.3) ----------

    // Recursively collects the .pkg files under a selected path. PS4 also
    // installs packages nested in archives; PS3's ZipUtil cannot enumerate
    // archive contents without extracting, so folders are walked for .pkg
    // files only (same as the native Install action).
    void CollectInstallPaths(const std::string &path, std::vector<std::string> *out, int depth = 0)
    {
        if (depth > 64)
            return;

        if (FS::IsFolder(path) != 1)
        {
            const std::string lower = Util::ToLower(path);
            if (Util::EndsWith(lower, ".pkg"))
                out->push_back(path);
            return;
        }

        int err = 0;
        std::vector<DirEntry> entries = FS::ListDir(path, &err);
        if (err)
            return;

        for (size_t i = 0; i < entries.size(); i++)
        {
            if (strcmp(entries[i].name.c_str(), "..") == 0)
                continue;
            CollectInstallPaths(entries[i].path, out, depth + 1);
        }
    }

    // POST /__local__/install — {items:[paths]}. Queues every package through
    // INSTALLER::InstallLocalPkg, exactly like the native Install action: the
    // package file is moved into the install task folder and a system task is
    // queued; the request answers once everything is queued (synchronous per
    // plan §2).
    enum MHD_Result HandleInstall(struct MHD_Connection *connection, json_object *body)
    {
        json_object *items = JsonGet(body, "items");
        if (items == nullptr || json_object_get_type(items) != json_type_array)
            return BadRequest(connection, "Required items parameter missing");

        std::vector<std::string> targets;
        const size_t len = json_object_array_length(items);
        for (size_t i = 0; i < len; i++)
        {
            const char *item = json_object_get_string(json_object_array_get_idx(items, i));
            if (item == nullptr)
                continue;
            CollectInstallPaths(item, &targets);
        }

        // Web-initiated install. PS3's InstallLocalPkg is fire-and-forget
        // (PDB creation, no wait loop), so there is no hand-off phase that
        // would need SetCancellable(false).
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_WEB);

        std::string failed_items;
        size_t installed = 0;
        for (size_t i = 0; i < targets.size(); i++)
        {
            if (Activities::Stopped())
                break;
            Activities::Item(activity.id, targets[i]);

            PKGHeader header;
            memset(&header, 0, sizeof(header));
            if (FS::Head(targets[i], &header, sizeof(header)) == 0 ||
                header.pkg_magic != PKG_MAGIC)
            {
                failed_items += targets[i] + ",";
                continue;
            }

            if (INSTALLER::InstallLocalPkg(targets[i], &header) <= 0)
                failed_items += targets[i] + ",";
            else
                installed++;
        }

        if (!failed_items.empty())
        {
            const std::string error_msg =
                "One or more file(s) failed to install. " + failed_items;
            if (installed > 0)
                activity.partial(error_msg);
            else
                activity.fail(error_msg);
            return Failed(connection, MHD_HTTP_OK, error_msg);
        }
        return Success(connection);
    }

    // Builds the {params, hasIcon} response from the pkg_info staging slot.
    // Must be called with g_pkg_tmp_mutex held (hasIcon reads the slot too).
    enum MHD_Result SendPkgInfoResponse(struct MHD_Connection *connection)
    {
        std::map<std::string, std::string> params;
        if (FS::FileExists(TMP_SFO_PATH))
        {
            const std::vector<char> sfo = FS::Load(TMP_SFO_PATH);
            if (!sfo.empty())
                params = SFO::GetParams(sfo.data(), sfo.size());
        }

        json_object *attributes = json_object_new_object();
        for (std::map<std::string, std::string>::const_iterator it = params.begin();
             it != params.end(); ++it)
        {
            json_object_object_add(attributes, it->first.c_str(),
                                   json_object_new_string(it->second.c_str()));
        }

        json_object *result = json_object_new_object();
        json_object_object_add(result, "params", attributes); // ownership transferred
        json_object_object_add(result, "hasIcon", json_object_new_boolean(FS::FileExists(TMP_ICON_PATH)));
        const char *str = json_object_to_json_string(result);
        const enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__local__/pkg_info — {item} → {params:{}, hasIcon}. Extracts
    // PARAM.SFO/ICON0.PNG from a local PKG (decrypting when needed, see
    // installer.cpp) and parses the SFO. Like PS4 the response is NOT wrapped
    // in "result": the UI reads both fields off the top level.
    enum MHD_Result HandlePkgInfo(struct MHD_Connection *connection, json_object *body)
    {
        const char *path = JsonStr(body, "item");
        if (path == nullptr)
            return BadRequest(connection, "Required item parameter missing");

        // Reading PARAM.SFO/ICON0 out of a (potentially large) package:
        // registered so a slow read is visible instead of looking like a hung
        // page.
        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_WEB);

        pthread_mutex_lock(&g_pkg_tmp_mutex);

        // Start clean so hasIcon reflects this package, not an earlier call.
        FS::Rm(TMP_SFO_PATH);
        FS::Rm(TMP_ICON_PATH);

        if (!INSTALLER::ExtractLocalPkg(path, TMP_SFO_PATH, TMP_ICON_PATH))
        {
            pthread_mutex_unlock(&g_pkg_tmp_mutex);
            activity.fail("Cannot read this package");
            return Failed(connection, MHD_HTTP_OK, "Cannot read this package");
        }

        const enum MHD_Result ret = SendPkgInfoResponse(connection);
        pthread_mutex_unlock(&g_pkg_tmp_mutex);
        return ret;
    }

    // GET /__local__/pkg_icon — the icon extracted by the most recent
    // /pkg_info call (like PS4, the query parameter is ignored). ServeWebFile
    // maps the .png suffix to image/png and 404s when the icon is absent.
    enum MHD_Result HandlePkgIcon(struct MHD_Connection *connection)
    {
        pthread_mutex_lock(&g_pkg_tmp_mutex);
        const enum MHD_Result ret = ServeWebFile(connection, TMP_ICON_PATH);
        pthread_mutex_unlock(&g_pkg_tmp_mutex);
        return ret;
    }

    // POST /__local__/compress — {items, destination, compressedFilename}.
    // Zips the selected paths into the destination folder (falling back to
    // the configured compressed-files folder, then the temp folder) and
    // leaves the archive on disk.
    enum MHD_Result HandleCompress(struct MHD_Connection *connection, json_object *body)
    {
        json_object *items = JsonGet(body, "items");
        const char *destination = JsonStr(body, "destination");
        const char *compressed_filename = JsonStr(body, "compressedFilename");
        if (items == nullptr || json_object_get_type(items) != json_type_array ||
            destination == nullptr || compressed_filename == nullptr)
            return BadRequest(connection, "Required items, destination, compressedFilename parameter missing");

        // The name is appended to the archive folder; keep it inside it.
        if (strchr(compressed_filename, '/') != nullptr ||
            strcmp(compressed_filename, ".") == 0 || strcmp(compressed_filename, "..") == 0)
            return BadRequest(connection, "Invalid compressedFilename");

        std::string folder = destination;
        if (folder.empty())
            folder = compressed_file_path;
        if (folder.empty())
            folder = temp_folder;
        if (!FS::FolderExists(folder.c_str()))
            FS::MkDirs(folder.c_str());

        const std::string zip_path = TrimSlash(folder) + "/" + compressed_filename;

        // Start from a clean archive: zip_open with ZIP_CREATE keeps existing
        // entries when the file is already there.
        if (FS::FileExists(zip_path.c_str()))
            FS::Rm(zip_path.c_str());

        Activities::Guard activity(ACTIVITY_COMPRESS, STR_COMPRESSING, ACTIVITY_WEB);
        Activities::Item(activity.id, zip_path);

        zip_t *zf = zip_open(zip_path.c_str(), ZIP_CREATE, NULL);
        if (zf == NULL)
        {
            activity.fail("Failed to create zip");
            return Failed(connection, MHD_HTTP_OK, "Failed to create zip");
        }

        const size_t len = json_object_array_length(items);
        for (size_t i = 0; i < len; i++)
        {
            if (Activities::Stopped())
                break;

            const char *item = json_object_get_string(json_object_array_get_idx(items, i));
            if (item == nullptr)
                continue;

            const std::string src(item);
            const size_t slash_pos = src.find_last_of('/');
            const int ret = ZipUtil::ZipAddPath(zf, src,
                                                slash_pos != std::string::npos ? (int)(slash_pos + 1) : 0);
            if (ret <= 0)
            {
                zip_close(zf);
                // Cancelled: keep the partial archive and answer quietly.
                if (Activities::Stopped())
                {
                    Activities::Finish(activity.id, ACTIVITY_CANCELLED);
                    return Success(connection);
                }
                FS::Rm(zip_path.c_str());
                activity.fail("Failed to create zip");
                return Failed(connection, MHD_HTTP_OK, "Failed to create zip");
            }
        }
        zip_close(zf);

        if (Activities::Stopped())
            Activities::Finish(activity.id, ACTIVITY_CANCELLED);
        return Success(connection);
    }

    // POST /__local__/extract — {item, destination, folderName}. Extracts the
    // archive into destination/folderName. PS3's ZipUtil has no "unsupported
    // format" case (libarchive opens every format it can), so failures
    // collapse into one message.
    enum MHD_Result HandleExtract(struct MHD_Connection *connection, json_object *body)
    {
        const char *item = JsonStr(body, "item");
        const char *destination = JsonStr(body, "destination");
        const char *folder_name = JsonStr(body, "folderName");
        if (item == nullptr || destination == nullptr || folder_name == nullptr)
            return BadRequest(connection, "Required item, destination, folderName parameter missing");

        const std::string extract_folder = std::string(destination) + "/" + folder_name;

        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_WEB);
        Activities::Item(activity.id, extract_folder);

        FS::MkDirs(extract_folder.c_str());

        DirEntry entry;
        entry.path = item;
        entry.isDir = false;

        if (ZipUtil::Extract(entry, extract_folder) != 1)
        {
            // A cancelled extraction keeps the files written so far and is not
            // reported as an error (the extract loop stops at the next entry).
            if (Activities::Stopped())
            {
                Activities::Finish(activity.id, ACTIVITY_CANCELLED);
                return Success(connection);
            }
            activity.fail("Failed to extract file");
            return Failed(connection, MHD_HTTP_OK, "Failed to extract file");
        }
        return Success(connection);
    }

    // ---------- /__local__/ M5: chunked upload (plan §4.2) ----------
    //
    // The web UI (App.tsx uploadFiles) POSTs each file as 1 MB
    // multipart/form-data chunks carrying the fields destination, _chunkSize,
    // _chunkNumber, _totalSize and the file part; an interrupted upload is
    // resumed from /uploadResumeSize. libmicrohttpd does not parse multipart,
    // so a small streaming parser (UploadParser) consumes the body chunk by
    // chunk and writes the file part straight to its fd: only a
    // delimiter-sized carry buffer is ever held in memory, so the body size
    // is unbounded. Chunk 0 recreates the file, later chunks first truncate
    // it back to their start offset so the append lands where the chunk
    // belongs (PS4 ref 4185-4392). Chunked uploads are not registered as
    // activities, so there is no cancellation mid-upload; an aborted upload
    // leaves its partial file behind for the resume path.

    static int HexDigit(char c)
    {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    // RFC 5987 "UTF-8''percent-encoded" ext-value; browsers send it for
    // non-ASCII filenames. False when the attribute is absent or malformed.
    static bool DecodeUtf8ExtValue(const std::string &value, std::string *out)
    {
        static const char kPrefix[] = "UTF-8''";
        const size_t prefix_len = sizeof(kPrefix) - 1;
        if (value.size() < prefix_len || value.compare(0, prefix_len, kPrefix) != 0)
            return false;

        std::string decoded;
        for (size_t i = prefix_len; i < value.size(); i++)
        {
            if (value[i] == '%' && i + 2 < value.size())
            {
                const int hi = HexDigit(value[i + 1]);
                const int lo = HexDigit(value[i + 2]);
                if (hi < 0 || lo < 0)
                    return false;
                decoded += (char)((hi << 4) | lo);
                i += 2;
            }
            else
            {
                decoded += value[i];
            }
        }

        *out = decoded;
        return true;
    }

    // Pulls name/filename/filename* out of a part's Content-Disposition
    // header line: "Content-Disposition: form-data; name=...; filename=...".
    // The type token before the first ';' is skipped; quoted values run to
    // their closing quote, so they may contain '=' or ';'.
    static bool ParseDisposition(const std::string &headers, std::string *name,
                                 std::string *filename, std::string *filename_ext)
    {
        static const char kCd[] = "Content-Disposition";
        const size_t cd = headers.find(kCd);
        if (cd == std::string::npos)
            return false;

        // Parameters live on this header line.
        size_t end = headers.find('\n', cd);
        if (end == std::string::npos)
            end = headers.size();

        // Skip the colon and the "form-data" type token up to the first ';'.
        size_t pos = cd + sizeof(kCd) - 1;
        while (pos < end && headers[pos] != ';')
            pos++;
        if (pos >= end)
            return false; // no parameters
        pos++;

        while (pos < end)
        {
            while (pos < end && (headers[pos] == ' ' || headers[pos] == '\t' ||
                                 headers[pos] == '\r'))
                pos++;
            if (pos >= end)
                break;

            const size_t eq = headers.find('=', pos);
            if (eq == std::string::npos || eq >= end)
                break;

            std::string key = headers.substr(pos, eq - pos);
            while (!key.empty() && (key[key.size() - 1] == ' ' || key[key.size() - 1] == '\t'))
                key.erase(key.size() - 1);

            std::string value;
            size_t next;
            if (eq + 1 < end && headers[eq + 1] == '"')
            {
                // Quoted value: up to the closing quote.
                const size_t close = headers.find('"', eq + 2);
                const size_t vend = (close != std::string::npos && close < end) ? close : end;
                value = headers.substr(eq + 2, vend - (eq + 2));
                next = (close != std::string::npos && close < end) ? close + 1 : end;
            }
            else
            {
                // Unquoted value: up to the next ';' or the end of the line.
                const size_t semi = headers.find(';', eq + 1);
                const size_t vend = (semi != std::string::npos && semi < end) ? semi : end;
                value = headers.substr(eq + 1, vend - (eq + 1));
                next = vend;
            }

            if (key == "name")
                *name = value;
            else if (key == "filename")
                *filename = value;
            else if (key == "filename*")
                *filename_ext = value;

            pos = next;
            while (pos < end && headers[pos] != ';')
                pos++;
            if (pos < end)
                pos++;
        }

        return true;
    }

    // Prepares the streaming parser: the boundary comes from the Content-Type
    // header. Called once, before the first body chunk arrives.
    static void UploadInit(UploadParser *up, struct MHD_Connection *connection)
    {
        static const char kBoundary[] = "boundary=";
        const char *ct = MHD_lookup_connection_value(connection, MHD_HEADER_KIND, "Content-Type");
        if (ct == nullptr)
        {
            up->parse_error = true;
            up->error = "Invalid multipart payload";
            return;
        }

        const std::string content_type(ct);
        const size_t bpos = content_type.find(kBoundary);
        if (bpos == std::string::npos)
        {
            up->parse_error = true;
            up->error = "Invalid multipart payload";
            return;
        }

        std::string boundary = content_type.substr(bpos + sizeof(kBoundary) - 1);
        const size_t semi = boundary.find(';');
        if (semi != std::string::npos)
            boundary = boundary.substr(0, semi);
        while (!boundary.empty() && (boundary[0] == ' ' || boundary[0] == '\t' || boundary[0] == '"'))
            boundary.erase(0, 1);
        while (!boundary.empty() && (boundary[boundary.size() - 1] == ' ' ||
                                     boundary[boundary.size() - 1] == '\t' ||
                                     boundary[boundary.size() - 1] == '"'))
            boundary.erase(boundary.size() - 1);
        if (boundary.empty() || boundary.size() > 70) // RFC 2046 limit
        {
            up->parse_error = true;
            up->error = "Invalid multipart payload";
            return;
        }

        up->dash = "--" + boundary;
        up->sep = "\r\n" + up->dash;
    }

    // Records a completed non-file field. The UI sends destination and the
    // chunk fields before the file part; _totalSize and unknown fields are
    // accepted and ignored (PS3 has no progress tracker).
    static void DispatchUploadField(UploadParser *up)
    {
        if (up->field_name == "destination")
        {
            up->destination = up->field_value;
            up->have_destination = true;
        }
        else if (up->field_name == "_chunkSize")
        {
            up->chunk_size = strtoull(up->field_value.c_str(), nullptr, 10);
        }
        else if (up->field_name == "_chunkNumber")
        {
            up->chunk_number = strtoull(up->field_value.c_str(), nullptr, 10);
        }
    }

    // Opens the chunk's output file under the request mutex (an FS mutation,
    // like the other POST handlers). Chunk 0 recreates the file; a later
    // chunk truncates it back to its start offset first so the append lands
    // where the chunk belongs. A missing/short/untrimmable file means the
    // partial data no longer matches this chunk (the page restarts it).
    static void OpenUploadFile(UploadParser *up)
    {
        pthread_mutex_lock(&g_request_mutex);

        const std::string new_file = up->destination + "/" + up->filename;

        if (up->chunk_number == 0)
        {
            up->fd = FS::Create(new_file);
            if (up->fd < 0)
                up->open_failed = true;
        }
        else
        {
            const uint64_t expected = up->chunk_number * up->chunk_size;
            const int64_t current = FS::GetSize(new_file);
            if (current >= 0 && (uint64_t)current == expected)
            {
                up->fd = FS::Append(new_file);
            }
            else if (current >= 0 && (uint64_t)current > expected &&
                     truncate(new_file.c_str(), (off_t)expected) == 0)
            {
                up->fd = FS::Append(new_file);
            }
            else
            {
                up->misaligned = true;
            }
            if (up->fd < 0 && !up->misaligned)
                up->open_failed = true;
        }

        pthread_mutex_unlock(&g_request_mutex);
    }

    // Writes file-part bytes that cannot belong to a separator.
    static void UploadWriteBody(UploadParser *up, const char *data, size_t size)
    {
        if (up->discard || up->fd < 0 || up->write_failed || size == 0)
            return;
        const int written = FS::Write(up->fd, data, (uint32_t)size);
        if ((size_t)written != size)
            up->write_failed = true;
    }

    // Consumes as much of the carry buffer as the current state allows. The
    // BODY state keeps back sep.size()-1 bytes so a separator split across
    // chunks is never written to the file; everything else streams through.
    static void UploadProcess(UploadParser *up)
    {
        while (!up->done && !up->parse_error)
        {
            if (up->state == UploadParser::PREAMBLE)
            {
                const size_t p = up->buf.find(up->dash);
                if (p == std::string::npos)
                {
                    if (up->buf.size() > 256)
                    {
                        up->parse_error = true;
                        up->error = "Invalid multipart payload";
                    }
                    return; // the first boundary may still be arriving
                }
                up->buf.erase(0, p + up->dash.size());
                up->state = UploadParser::AFTER_SEP;
                continue;
            }

            if (up->state == UploadParser::AFTER_SEP)
            {
                // Just consumed "--boundary" (first boundary) or
                // "\r\n--boundary" (part separator); "--" closes the
                // multipart, CRLF starts the next part. A 1-byte chunk may
                // leave the decision to the next call, so this is a state
                // and not an inline look-ahead.
                if (up->buf.size() < 2)
                    return;
                if (up->buf.compare(0, 2, "--") == 0)
                {
                    up->buf.erase(0, 2);
                    up->done = true;
                    return;
                }
                if (up->buf.compare(0, 2, "\r\n") == 0)
                {
                    up->buf.erase(0, 2);
                    up->state = UploadParser::HEADERS;
                    continue;
                }
                up->parse_error = true;
                up->error = "Invalid multipart payload";
                return;
            }

            if (up->state == UploadParser::HEADERS)
            {
                const size_t p = up->buf.find("\r\n\r\n");
                if (p == std::string::npos)
                {
                    if (up->buf.size() > 8192)
                    {
                        up->parse_error = true;
                        up->error = "Invalid multipart payload";
                    }
                    return; // the header block may still be arriving
                }

                std::string name, filename, filename_ext;
                ParseDisposition(up->buf.substr(0, p), &name, &filename, &filename_ext);
                up->buf.erase(0, p + 4);

                if (name != "file")
                {
                    up->field_name = name;
                    up->field_value.clear();
                    up->state = UploadParser::FIELD;
                    continue;
                }

                if (up->saw_file_part)
                {
                    // The UI sends one file part; drop any duplicate.
                    up->discard = true;
                    up->state = UploadParser::BODY;
                    continue;
                }

                if (!filename_ext.empty() && !DecodeUtf8ExtValue(filename_ext, &filename))
                {
                    up->parse_error = true;
                    up->error = "Invalid multipart payload";
                    return;
                }
                if (filename.empty())
                {
                    up->parse_error = true;
                    up->error = "Invalid multipart payload";
                    return;
                }
                if (filename.find('/') != std::string::npos ||
                    filename == "." || filename == "..")
                {
                    // The filename is appended to the destination; keep it
                    // one component deep (the PS4 server does not check this).
                    up->parse_error = true;
                    up->error = "Invalid filename";
                    return;
                }
                if (!up->have_destination || up->destination.empty())
                {
                    // The UI sends the fields before the file part; without
                    // a destination there is nowhere to write.
                    up->parse_error = true;
                    up->error = "Required destination parameter missing";
                    return;
                }

                up->saw_file_part = true;
                up->filename = filename;
                OpenUploadFile(up);
                up->state = UploadParser::BODY;
                continue;
            }

            if (up->state == UploadParser::FIELD)
            {
                const size_t p = up->buf.find(up->sep);
                if (p == std::string::npos)
                {
                    if (up->buf.size() > 4096)
                    {
                        up->parse_error = true;
                        up->error = "Invalid multipart payload";
                    }
                    return; // the field value may still be arriving
                }
                up->field_value.append(up->buf, 0, p);
                DispatchUploadField(up);
                up->buf.erase(0, p + up->sep.size());
                up->state = UploadParser::AFTER_SEP;
                continue;
            }

            if (up->state == UploadParser::BODY)
            {
                const size_t p = up->buf.find(up->sep);
                if (p == std::string::npos)
                {
                    // Write everything that cannot be the start of a
                    // separator; keep the tail as carry.
                    const size_t keep = up->sep.size() - 1;
                    if (up->buf.size() > keep)
                    {
                        const size_t emit = up->buf.size() - keep;
                        UploadWriteBody(up, up->buf.data(), emit);
                        up->buf.erase(0, emit);
                    }
                    return;
                }

                UploadWriteBody(up, up->buf.data(), p);
                up->buf.erase(0, p + up->sep.size());
                up->state = UploadParser::AFTER_SEP;
                continue;
            }
        }
    }

    // Feeds one libmicrohttpd upload_data chunk to the parser.
    static void UploadFeed(UploadParser *up, const char *data, size_t size)
    {
        if (up->done || up->parse_error)
            return; // drain the rest of the body
        up->buf.append(data, size);
        UploadProcess(up);
    }

    // Final call of an upload request: close the file and answer. The state
    // decides which response the page expects (plan §4.2 / PS4 ref 4185+).
    enum MHD_Result HandleUploadFinal(struct MHD_Connection *connection, UploadParser *up)
    {
        if (up->fd >= 0)
        {
            FS::Close(up->fd);
            up->fd = -1;
        }

        enum MHD_Result ret;
        if (up->parse_error)
            ret = BadRequest(connection, up->error);
        else if (!up->saw_file_part)
            ret = BadRequest(connection, "Required file part missing");
        else if (!up->done)
            // The body ended before the closing boundary; the partial file
            // stays on disk so the resume path can pick it up.
            ret = BadRequest(connection, "Invalid multipart payload");
        else if (up->misaligned)
            ret = Failed(connection, MHD_HTTP_OK,
                         "The partial file on the console no longer matches this upload; restarting it");
        else if (up->open_failed)
            ret = Failed(connection, MHD_HTTP_OK, "Cannot create this file");
        else if (up->write_failed)
            ret = Failed(connection, MHD_HTTP_OK, "Failed to write the file");
        else
            ret = Success(connection);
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

    // ---------- /__remote__/ endpoints (REMOTE_ENDPOINTS_PLAN R1) ----------
    // Navigation and mutations on the active (or named) site. They run outside
    // the global request mutex (see HandlePost), hold a pooled client for
    // their own work only, and never touch the native UI's globals. Response
    // shapes and error strings match PS4 (plan §2/§5.10).

    // Shared prologue: resolves the site and checks out a pooled client for
    // this request (never RemotePool::CurrentClient(), which would share the
    // native UI's browsing client). On failure the error response is queued
    // here and nullptr is returned; the caller's `held` keeps the connection
    // checked out of the pool until it goes out of scope.
    RemoteClient *AcquireRemoteClient(struct MHD_Connection *connection,
                                      const SiteSnapshot &site,
                                      std::shared_ptr<RemoteClient> *held)
    {
        if (!site.found)
        {
            Failed(connection, MHD_HTTP_OK, "Unknown site");
            return nullptr;
        }

        *held = RemotePool::AcquireShared(site.settings);
        if (*held == nullptr)
        {
            Failed(connection, MHD_HTTP_OK, "Could not connect");
            return nullptr;
        }
        return held->get();
    }

    // Folder probe for the copy/move fallback: lists the item's parent folder
    // and looks the item up by name. The parent's listing is the only
    // authoritative source — a client's ListDir on a file path can fall back
    // to the parent directory (FTP: the CWD fails but the LIST still runs),
    // and stat-based sizes are unreliable for folders (NFS). A path missing
    // from its parent's listing (or an unreadable parent) probes as a file,
    // so the transfer simply fails without touching anything.
    bool RemoteProbeIsDir(RemoteClient *client, const std::string &path)
    {
        const std::string name = BaseName(path);
        if (name.empty())
            return true; // trailing slash: treat as a folder

        std::string parent;
        const size_t slash = path.find_last_of('/');
        if (slash == std::string::npos || slash == 0)
            parent = "/";
        else
            parent = path.substr(0, slash);

        std::vector<DirEntry> entries = client->ListDir(parent);
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (entries[i].name == name)
                return entries[i].isDir;
        }
        return false;
    }

    // Appends an item's name to a destination folder (PS4 copy/move shape).
    std::string RemoteTargetPath(const std::string &dest, const std::string &source)
    {
        std::string target = dest;
        if (!target.empty() && target[target.size() - 1] != '/')
            target += "/";
        return target + BaseName(source);
    }

    // POST /__remote__/list — {site?,path?} → {site,path,entries}. Like PS4
    // the response is NOT wrapped in "result" (the UI tolerates either).
    enum MHD_Result HandleRemoteList(struct MHD_Connection *connection, json_object *body)
    {
        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        const char *path = JsonStr(body, "path");
        const std::string target = (path != nullptr && path[0] != '\0')
                                       ? std::string(path)
                                       : std::string(site.settings.default_directory);

        std::vector<DirEntry> files = client->ListDir(target);

        json_object *entries = json_object_new_array();
        for (size_t i = 0; i < files.size(); i++)
        {
            const DirEntry &entry = files[i];
            if (strcmp(entry.name.c_str(), "..") == 0)
                continue;

            char display_date[32] = "";
            if (entry.modified.year != 0)
            {
                snprintf(display_date, sizeof(display_date), "%04d-%02d-%02d %02d:%02d:%02d",
                         entry.modified.year, entry.modified.month, entry.modified.day,
                         entry.modified.hours, entry.modified.minutes, entry.modified.seconds);
            }

            char size_str[32];
            if (entry.isDir)
                size_str[0] = '\0';
            else
                snprintf(size_str, sizeof(size_str), "%llu", (unsigned long long)entry.file_size);

            json_object *item = json_object_new_object();
            json_object_object_add(item, "name", json_object_new_string(entry.name.c_str()));
            json_object_object_add(item, "type", json_object_new_string(entry.isDir ? "dir" : "file"));
            json_object_object_add(item, "size", json_object_new_string(size_str));
            json_object_object_add(item, "date", json_object_new_string(display_date));
            json_object_object_add(item, "rights", json_object_new_string(entry.rights));
            json_object_array_add(entries, item);
        }

        json_object *result = json_object_new_object();
        json_object_object_add(result, "site", json_object_new_string(site.name.c_str()));
        json_object_object_add(result, "path", json_object_new_string(target.c_str()));
        json_object_object_add(result, "entries", entries); // ownership transferred
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__remote__/disconnect — {site?}: closes the site's idle pooled
    // connections. The native UI's own browsing client (remoteclient) is left
    // alone; workers currently holding a pooled client finish first.
    enum MHD_Result HandleRemoteDisconnect(struct MHD_Connection *connection, json_object *body)
    {
        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        if (!site.found)
            return Failed(connection, MHD_HTTP_OK, "Unknown site");

        RemotePool::ClearFor(site.settings);
        return Success(connection);
    }

    // POST /__remote__/mkdir — {site?,path}.
    enum MHD_Result HandleRemoteMkdir(struct MHD_Connection *connection, json_object *body)
    {
        const char *path = JsonStr(body, "path");
        if (path == nullptr || path[0] == '\0')
            return BadRequest(connection, "Missing path");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        if (!client->Mkdir(path))
            return Failed(connection, MHD_HTTP_OK, "Cannot create this folder");
        return Success(connection);
    }

    // POST /__remote__/rename — {site?,item,newItemPath}.
    enum MHD_Result HandleRemoteRename(struct MHD_Connection *connection, json_object *body)
    {
        const char *item = JsonStr(body, "item");
        const char *new_item = JsonStr(body, "newItemPath");
        if (item == nullptr || new_item == nullptr)
            return BadRequest(connection, "Missing item or newItemPath");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        if (!client->Rename(item, new_item))
            return Failed(connection, MHD_HTTP_OK, "Cannot rename this item");
        return Success(connection);
    }

    // POST /__remote__/remove — {site?,files:[],dirs:[]}. Files go through
    // Delete, folders through the recursive DeleteRemoteTree walk (the walk
    // checks the tracker's stop flag, so a cancel unwinds mid-tree).
    enum MHD_Result HandleRemoteRemove(struct MHD_Connection *connection, json_object *body)
    {
        json_object *files = JsonGet(body, "files");
        json_object *dirs = JsonGet(body, "dirs");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        Activities::Guard activity(ACTIVITY_DELETE, STR_DELETING, ACTIVITY_WEB, ACTIVITY_REMOTE);

        std::string failed_items;
        size_t count = 0;

        if (files != nullptr && json_object_get_type(files) == json_type_array)
        {
            const size_t len = json_object_array_length(files);
            for (size_t i = 0; i < len; i++)
            {
                const char *item = json_object_get_string(json_object_array_get_idx(files, i));
                if (item == nullptr)
                    continue;
                Activities::Item(activity.id, item);
                count++;
                if (!client->Delete(item))
                    failed_items += std::string(item) + ",";
            }
        }

        if (dirs != nullptr && json_object_get_type(dirs) == json_type_array)
        {
            const size_t len = json_object_array_length(dirs);
            for (size_t i = 0; i < len; i++)
            {
                const char *item = json_object_get_string(json_object_array_get_idx(dirs, i));
                if (item == nullptr)
                    continue;
                Activities::Item(activity.id, item);
                count++;
                if (!Actions::DeleteRemoteTree(client, item))
                {
                    // A cancel mid-tree is not a failure.
                    if (!Activities::Stopped())
                        failed_items += std::string(item) + ",";
                }
            }
        }

        if (count == 0)
        {
            activity.fail("Nothing to remove");
            return BadRequest(connection, "Nothing to remove");
        }
        if (!failed_items.empty() && !Activities::Stopped())
        {
            activity.fail("Failed to remove: " + failed_items);
            return Failed(connection, MHD_HTTP_OK, "Failed to remove: " + failed_items);
        }
        return Success(connection);
    }

    // POST /__remote__/newfile — {site?,path}: an empty file on the remote
    // site, staged through a uniquely named local temp file (the fixed PS4
    // name would collide between concurrent requests, plan §2).
    enum MHD_Result HandleRemoteNewFile(struct MHD_Connection *connection, json_object *body)
    {
        const char *path = JsonStr(body, "path");
        if (path == nullptr || path[0] == '\0')
            return BadRequest(connection, "Missing path");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        const std::string temp_path = FS::CreateTempFile("web_remote");
        if (temp_path.empty())
            return Failed(connection, MHD_HTTP_OK, "Cannot create a temporary file");

        const bool ok = client->Put(temp_path, path) != 0;
        FS::Rm(temp_path);

        if (!ok)
            return Failed(connection, MHD_HTTP_OK, "Cannot create this file");
        return Success(connection);
    }

    // POST /__remote__/getContent — {site?,item} → {result:"<text>"}. The
    // file is staged through a unique temp file and read back.
    enum MHD_Result HandleRemoteGetContent(struct MHD_Connection *connection, json_object *body)
    {
        const char *item = JsonStr(body, "item");
        if (item == nullptr)
            return BadRequest(connection, "Required item parameter missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        const std::string temp_path = FS::CreateTempFile("web_remote");
        if (temp_path.empty())
            return Failed(connection, MHD_HTTP_OK, "Cannot read this file");

        const bool ok = client->Get(temp_path, item) != 0;
        std::vector<char> content;
        if (ok)
            content = FS::Load(temp_path);
        FS::Rm(temp_path);

        if (!ok)
            return Failed(connection, MHD_HTTP_OK, "Cannot read this file");

        const std::string text(content.data(), content.size());
        json_object *result = json_object_new_object();
        json_object_object_add(result, "result", json_object_new_string(text.c_str()));
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // POST /__remote__/edit — {site?,item,content}: stages the content in a
    // unique temp file and uploads it over the remote item.
    enum MHD_Result HandleRemoteEdit(struct MHD_Connection *connection, json_object *body)
    {
        const char *item = JsonStr(body, "item");
        json_object *content_obj = JsonGet(body, "content");
        if (item == nullptr || content_obj == nullptr)
            return BadRequest(connection, "Required item or content parameter missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        const std::string temp_path = FS::CreateTempFile("web_remote");
        if (temp_path.empty() ||
            !FS::Save(temp_path, json_object_get_string(content_obj),
                      (uint32_t)json_object_get_string_len(content_obj)))
        {
            if (!temp_path.empty())
                FS::Rm(temp_path);
            return Failed(connection, MHD_HTTP_OK, "Cannot stage the edited file");
        }

        const bool ok = client->Put(temp_path, item) != 0;
        FS::Rm(temp_path);

        if (!ok)
            return Failed(connection, MHD_HTTP_OK, "Cannot save this file");
        return Success(connection);
    }

    // POST /__remote__/copy — {site?,items:[paths],dest}. Only WebDAV has a
    // server-side Copy; every other writable client falls back to the
    // recursive Get+Put walk (Actions::CopyRemoteTree), per plan §2.
    enum MHD_Result HandleRemoteCopy(struct MHD_Connection *connection, json_object *body)
    {
        json_object *items = JsonGet(body, "items");
        const char *dest = JsonStr(body, "dest");
        if (items == nullptr || json_object_get_type(items) != json_type_array || dest == nullptr)
            return BadRequest(connection, "Required items and dest parameters missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        const bool native = (client->SupportedActions() & REMOTE_ACTION_COPY) != 0;

        Activities::Guard activity(ACTIVITY_COPY, STR_COPYING, ACTIVITY_WEB, ACTIVITY_REMOTE);

        std::string failed_items;
        size_t failed_count = 0;
        const size_t len = json_object_array_length(items);
        for (size_t i = 0; i < len; i++)
        {
            if (Activities::Stopped())
                break;

            const char *item = json_object_get_string(json_object_array_get_idx(items, i));
            if (item == nullptr)
                continue;
            Activities::Item(activity.id, item);

            const std::string source(item);
            const std::string target = RemoteTargetPath(dest, source);

            bool ok;
            if (native)
                ok = client->Copy(source, target) != 0;
            else
                ok = Actions::CopyRemoteTree(client, source, target, RemoteProbeIsDir(client, source));

            if (!ok && !Activities::Stopped())
            {
                failed_items += source + ",";
                failed_count++;
            }
        }

        // A cancelled copy is not a failure.
        if (!failed_items.empty() && !Activities::Stopped())
        {
            if (failed_count < len)
                activity.partial("Failed to copy: " + failed_items);
            else
                activity.fail("Failed to copy: " + failed_items);
            return Failed(connection, MHD_HTTP_OK, "Failed to copy: " + failed_items);
        }
        return Success(connection);
    }

    // POST /__remote__/move — {site?,items:[paths],dest}. Native Move where
    // supported (WebDAV); otherwise the tree is copied and the source deleted.
    enum MHD_Result HandleRemoteMove(struct MHD_Connection *connection, json_object *body)
    {
        json_object *items = JsonGet(body, "items");
        const char *dest = JsonStr(body, "dest");
        if (items == nullptr || json_object_get_type(items) != json_type_array || dest == nullptr)
            return BadRequest(connection, "Required items and dest parameters missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        const bool native = (client->SupportedActions() & REMOTE_ACTION_COPY) != 0;

        Activities::Guard activity(ACTIVITY_MOVE, STR_MOVING, ACTIVITY_WEB, ACTIVITY_REMOTE);

        std::string failed_items;
        size_t failed_count = 0;
        const size_t len = json_object_array_length(items);
        for (size_t i = 0; i < len; i++)
        {
            if (Activities::Stopped())
                break;

            const char *item = json_object_get_string(json_object_array_get_idx(items, i));
            if (item == nullptr)
                continue;
            Activities::Item(activity.id, item);

            const std::string source(item);
            const std::string target = RemoteTargetPath(dest, source);

            bool ok;
            if (native)
                ok = client->Move(source, target) != 0;
            else
            {
                const bool is_dir = RemoteProbeIsDir(client, source);
                ok = Actions::CopyRemoteTree(client, source, target, is_dir);
                if (ok)
                    ok = is_dir ? Actions::DeleteRemoteTree(client, source)
                                : client->Delete(source) != 0;
            }

            if (!ok && !Activities::Stopped())
            {
                failed_items += source + ",";
                failed_count++;
            }
        }

        // A cancelled move is not a failure.
        if (!failed_items.empty() && !Activities::Stopped())
        {
            if (failed_count < len)
                activity.partial("Failed to move: " + failed_items);
            else
                activity.fail("Failed to move: " + failed_items);
            return Failed(connection, MHD_HTTP_OK, "Failed to move: " + failed_items);
        }
        return Success(connection);
    }

    // ---------- /__remote__/ R2: archives & package view ----------

    // POST /__remote__/extract — {site?,item,destination,folderName}: extracts
    // an archive that lives on the remote site into a local folder, through
    // the same libarchive path as the local endpoint (with a remote client).
    // Like M4's local extract this is registered as a web-origin activity,
    // cancellable from either UI.
    enum MHD_Result HandleRemoteExtract(struct MHD_Connection *connection, json_object *body)
    {
        const char *item = JsonStr(body, "item");
        const char *destination = JsonStr(body, "destination");
        const char *folder_name = JsonStr(body, "folderName");
        if (item == nullptr || destination == nullptr || folder_name == nullptr)
            return BadRequest(connection, "Required item, destination, folderName parameter missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_WEB, ACTIVITY_REMOTE);

        const std::string extract_folder = std::string(destination) + "/" + folder_name;
        Activities::Item(activity.id, extract_folder);
        FS::MkDirs(extract_folder);

        DirEntry entry;
        entry.path = item;
        entry.isDir = false;

        if (ZipUtil::Extract(entry, extract_folder, client) != 1)
        {
            // A cancelled extraction keeps the files written so far.
            if (Activities::Stopped())
            {
                Activities::Finish(activity.id, ACTIVITY_CANCELLED);
                return Success(connection);
            }
            activity.fail("Failed to extract file");
            return Failed(connection, MHD_HTTP_OK, "Failed to extract file");
        }
        return Success(connection);
    }

    // POST /__remote__/pkg_info — {site?,path} → {params:{},hasIcon}. Same
    // staging slot as the local endpoint (g_pkg_tmp_mutex, plan §5.4); like
    // PS4 the response is NOT wrapped in "result". Registered as an activity:
    // reading the package can mean a full remote download.
    enum MHD_Result HandleRemotePkgInfo(struct MHD_Connection *connection, json_object *body)
    {
        const char *path = JsonStr(body, "path");
        if (path == nullptr)
            return BadRequest(connection, "Required path parameter missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_WEB, ACTIVITY_REMOTE);

        pthread_mutex_lock(&g_pkg_tmp_mutex);

        // Start clean so hasIcon reflects this package, not an earlier call.
        FS::Rm(TMP_SFO_PATH);
        FS::Rm(TMP_ICON_PATH);

        if (!INSTALLER::ExtractRemotePkg(client, path, TMP_SFO_PATH, TMP_ICON_PATH))
        {
            pthread_mutex_unlock(&g_pkg_tmp_mutex);
            activity.fail("Cannot read this package");
            return Failed(connection, MHD_HTTP_OK, "Cannot read this package");
        }

        const enum MHD_Result ret = SendPkgInfoResponse(connection);
        pthread_mutex_unlock(&g_pkg_tmp_mutex);
        return ret;
    }

    // GET /__remote__/pkg_icon?t= — the icon extracted by the most recent
    // pkg_info call (remote or local; like PS4 the query is ignored). The
    // local /__local__/pkg_icon serves the same slot.
    enum MHD_Result HandleRemotePkgIcon(struct MHD_Connection *connection)
    {
        pthread_mutex_lock(&g_pkg_tmp_mutex);
        const enum MHD_Result ret = ServeWebFile(connection, TMP_ICON_PATH);
        pthread_mutex_unlock(&g_pkg_tmp_mutex);
        return ret;
    }

    // ---------- /__remote__/ R3: install & async copy ----------

    // True when `path` is listed in its parent folder. The parent's listing
    // is the only authoritative source: a client's ListDir on a missing path
    // can fall back to the current directory (FTP) and leak its siblings.
    bool RemotePathExists(RemoteClient *client, const std::string &path)
    {
        const std::string name = BaseName(path);
        if (name.empty())
            return true;

        std::string parent;
        const size_t slash = path.find_last_of('/');
        if (slash == std::string::npos || slash == 0)
            parent = "/";
        else
            parent = path.substr(0, slash);

        std::vector<DirEntry> entries = client->ListDir(parent);
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (entries[i].name == name)
                return true;
        }
        return false;
    }

    // Collects installable packages under a remote path: the path itself when
    // it is a .pkg, otherwise a recursive walk for .pkg files. PS3 has no
    // archive-install machinery, so archives are not unpacked.
    void CollectRemotePkgPaths(RemoteClient *client, const std::string &path,
                               std::vector<std::string> *out, int depth)
    {
        if (depth > 8)
            return;

        if (Util::EndsWith(Util::ToLower(path), ".pkg"))
        {
            out->push_back(path);
            return;
        }

        // Only the top-level path is unverified (children come from a valid
        // listing); a missing folder would otherwise leak the parent listing
        // through FTP's ListDir fallback and install unrelated .pkg siblings.
        if (depth == 0 && !RemotePathExists(client, path))
            return;

        std::vector<DirEntry> entries = client->ListDir(path);
        for (size_t i = 0; i < entries.size(); i++)
        {
            const DirEntry &entry = entries[i];
            if (strcmp(entry.name.c_str(), ".") == 0 || strcmp(entry.name.c_str(), "..") == 0)
                continue;
            if (entry.isDir)
                CollectRemotePkgPaths(client, entry.path, out, depth + 1);
            else if (Util::EndsWith(Util::ToLower(entry.name), ".pkg"))
                out->push_back(entry.path);
        }
    }

    // POST /__remote__/install_pkg — {site?,path,size?}: installs a remote
    // package on the console. Synchronous by plan decision; registered as a
    // web-origin activity so both UIs see it and can cancel it (the download
    // inside InstallPkgByDownload polls Stopped()). PS3 has no archive-install
    // machinery, so only direct .pkg files (or .pkg files inside a folder) are
    // installed.
    enum MHD_Result HandleRemoteInstallPkg(struct MHD_Connection *connection, json_object *body)
    {
        const char *path = JsonStr(body, "path");
        if (path == nullptr)
            return BadRequest(connection, "Required path parameter missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        std::shared_ptr<RemoteClient> held;
        RemoteClient *client = AcquireRemoteClient(connection, site, &held);
        if (client == nullptr)
            return MHD_YES; // error already queued

        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_WEB, ACTIVITY_REMOTE);

        std::vector<std::string> targets;
        CollectRemotePkgPaths(client, path, &targets, 0);
        if (targets.empty())
        {
            activity.fail("No package found in this folder");
            return Failed(connection, MHD_HTTP_OK, "No package found in this folder");
        }

        int installed = 0;
        std::string failed_items;
        for (size_t i = 0; i < targets.size(); i++)
        {
            if (Activities::Stopped())
                break;
            Activities::Item(activity.id, targets[i]);

            PKGHeader header;
            memset(&header, 0, sizeof(header));
            if (client->Head(targets[i], &header, sizeof(header)) != 1 ||
                header.pkg_magic != PKG_MAGIC)
            {
                failed_items += targets[i] + ",";
                continue;
            }

            int ret = 0;
            if (site.settings.enable_bd)
            {
                // Anonymous WebDAV/HTTP sites can hand the URL to the
                // console's package queue instead of downloading first, like
                // the native background-download path.
                const std::string url = INSTALLER::getRemoteUrl(client, site.settings, targets[i], true);
                if (!url.empty() && INSTALLER::InstallRemotePkg(url, &header) != 0)
                    ret = 1;
            }
            if (ret == 0)
                ret = Actions::InstallPkgByDownload(client, targets[i], &header);

            if (ret != 0)
                installed++;
            else
                failed_items += targets[i] + ",";
        }

        if (!failed_items.empty())
        {
            const std::string error_msg =
                "One or more file(s) failed to install. " + failed_items;
            if (installed > 0)
                activity.partial(error_msg);
            else
                activity.fail(error_msg);
            return Failed(connection, MHD_HTTP_OK, error_msg);
        }
        return Success(connection);
    }

    // Copy job for the async local→remote copy (copy_from_local). The worker
    // owns its own pooled client; the handler owns the job until the thread
    // starts.
    struct CopyItem
    {
        std::string path;
        bool is_dir = false;
    };

    struct CopyJob
    {
        std::string id;
        std::string dest;
        std::vector<CopyItem> items;
        std::set<std::string> skip; // destination paths the user chose to skip
        RemoteSettings settings = {}; // snapshot; the worker owns its client
        uint64_t total = 0;
        bool to_remote = true; // copy_from_local vs copy_from_remote
    };

    // Accepts plain path strings or {path, is_dir} objects (PS4 shape).
    void ParseCopyItems(json_object *items, std::vector<CopyItem> *out)
    {
        const size_t count = json_object_array_length(items);
        for (size_t i = 0; i < count; i++)
        {
            json_object *entry = json_object_array_get_idx(items, i);
            if (entry == nullptr)
                continue;

            if (json_object_get_type(entry) == json_type_object)
            {
                const char *path = json_object_get_string(JsonGet(entry, "path"));
                if (path == nullptr)
                    continue;

                CopyItem item;
                item.path = path;
                json_object *dir = JsonGet(entry, "is_dir");
                item.is_dir = dir != nullptr && json_object_get_boolean(dir) != 0;
                out->push_back(item);
            }
            else
            {
                const char *path = json_object_get_string(entry);
                if (path != nullptr)
                {
                    CopyItem item;
                    item.path = path;
                    out->push_back(item);
                }
            }
        }
    }

    // Conflict probe: walks the local tree and reports remote destinations
    // that already exist (PS4 shape: full target paths).
    void ProbeLocalConflicts(RemoteClient *client, const std::string &src,
                             const std::string &dest, json_object *conflicts)
    {
        if (FS::IsFolder(src) == 1)
        {
            int err = 0;
            std::vector<DirEntry> entries = FS::ListDir(src, &err);
            if (err)
                return;

            for (size_t i = 0; i < entries.size(); i++)
            {
                if (!entries[i].selectable)
                    continue;
                const std::string target = dest + "/" + entries[i].name;
                if (entries[i].isDir)
                    ProbeLocalConflicts(client, entries[i].path, target, conflicts);
                else if (client->FileExists(target))
                    json_object_array_add(conflicts, json_object_new_string(target.c_str()));
            }
            return;
        }

        if (client->FileExists(dest))
            json_object_array_add(conflicts, json_object_new_string(dest.c_str()));
    }

    uint64_t LocalTreeSize(const std::string &path, const std::set<std::string> &skip)
    {
        int err = 0;
        std::vector<DirEntry> entries = FS::ListDir(path, &err);
        if (err)
            return 0;

        uint64_t total = 0;
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (!entries[i].selectable)
                continue;
            if (entries[i].isDir)
                total += LocalTreeSize(entries[i].path, skip);
            else if (skip.find(entries[i].path) == skip.end())
                total += (uint64_t)entries[i].file_size;
        }
        return total;
    }

    // Conflict probe for remote→local copies: walks the remote tree and
    // reports local destinations that already exist (PS4 shape: full paths).
    void ProbeRemoteConflicts(RemoteClient *client, const std::string &src,
                              const std::string &dest, bool is_dir, json_object *conflicts)
    {
        if (is_dir)
        {
            std::vector<DirEntry> entries = client->ListDir(src);
            for (size_t i = 0; i < entries.size(); i++)
            {
                if (strcmp(entries[i].name.c_str(), ".") == 0 ||
                    strcmp(entries[i].name.c_str(), "..") == 0)
                    continue;
                const std::string target = dest + "/" + entries[i].name;
                ProbeRemoteConflicts(client, entries[i].path, target, entries[i].isDir, conflicts);
            }
            return;
        }

        if (FS::FileExists(dest))
            json_object_array_add(conflicts, json_object_new_string(dest.c_str()));
    }

    uint64_t RemoteTreeSize(RemoteClient *client, const std::string &path, const std::set<std::string> &skip)
    {
        std::vector<DirEntry> entries = client->ListDir(path);
        uint64_t total = 0;
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (strcmp(entries[i].name.c_str(), ".") == 0 ||
                strcmp(entries[i].name.c_str(), "..") == 0)
                continue;
            if (entries[i].isDir)
                total += RemoteTreeSize(client, entries[i].path, skip);
            else if (skip.find(entries[i].path) == skip.end())
                total += entries[i].file_size;
        }
        return total;
    }

    // Recursive local→remote copy with per-file tracker updates. Mirror of
    // Actions::CopyLocalToRemoteTree with the job's skip list and progress.
    bool CopyLocalToRemoteJob(RemoteClient *client, const CopyJob *job, const std::string &src,
                              const std::string &dest, uint64_t *loaded, std::string *failed)
    {
        if (Activities::Stopped())
            return false;
        if (job->skip.find(dest) != job->skip.end())
            return true;

        if (FS::IsFolder(src) == 1)
        {
            client->Mkdir(dest);

            int err = 0;
            std::vector<DirEntry> entries = FS::ListDir(src, &err);
            if (err)
            {
                *failed += src + ",";
                return false;
            }

            bool ok = true;
            for (size_t i = 0; i < entries.size(); i++)
            {
                if (!entries[i].selectable)
                    continue;
                const std::string target = dest + "/" + entries[i].name;
                if (!CopyLocalToRemoteJob(client, job, entries[i].path, target, loaded, failed))
                    ok = false;
            }
            return ok;
        }

        UpdateTransfer(job->id, *loaded, job->total, BaseName(src));
        const int64_t size = FS::GetSize(src);
        if (client->Put(src, dest) == 0)
        {
            *failed += src + ",";
            return false;
        }
        if (size > 0)
            *loaded += (uint64_t)size;
        UpdateTransfer(job->id, *loaded, job->total, BaseName(src));
        return true;
    }

    // Recursive remote→local copy with per-file tracker updates. Large files
    // on range-capable clients download through "<dest>.part" and resume from
    // its size on the next run; a failed file's partial stays behind for that
    // resume instead of being removed.
    bool CopyRemoteToLocalJob(RemoteClient *client, const CopyJob *job, const std::string &src,
                              const std::string &dest, bool is_dir, uint64_t *loaded, std::string *failed)
    {
        if (Activities::Stopped())
            return false;
        if (job->skip.find(dest) != job->skip.end())
            return true;

        if (is_dir)
        {
            FS::MkDirs(dest);

            std::vector<DirEntry> entries = client->ListDir(src);
            bool ok = true;
            for (size_t i = 0; i < entries.size(); i++)
            {
                if (strcmp(entries[i].name.c_str(), ".") == 0 ||
                    strcmp(entries[i].name.c_str(), "..") == 0)
                    continue;
                const std::string target = dest + "/" + entries[i].name;
                if (!CopyRemoteToLocalJob(client, job, entries[i].path, target, entries[i].isDir, loaded, failed))
                    ok = false;
            }
            return ok;
        }

        UpdateTransfer(job->id, *loaded, job->total, BaseName(src));
        int64_t size = 0;
        client->Size(src, &size);

        // Same resumable path as the native UI: download through a local
        // .part file, resuming from its size when the server honours ranges.
        // The partial file is kept so a retry or a later run continues it.
        // Large files go through the parallel partitioned download when the
        // site's parallel_download_threads setting asks for it.
        if (size > 0 && (uint64_t)size > (uint64_t)job->settings.resume_file_size && client->SupportsRange(src))
        {
            int ret;
            if (job->settings.parallel_download_threads > 1)
            {
                // Workers stream the partitions over their own pooled
                // connections to this site; the hook keeps the transfer bar
                // moving as the pieces land.
                ParallelTransferProgress progress = { job->id, *loaded, job->total };
                ret = Actions::DownloadFileParallel(&job->settings, client, src.c_str(), dest.c_str(),
                                                    (uint64_t)size, ParallelTransferProgressFn, &progress);
            }
            else
            {
                ret = Actions::DownloadFileResumable(client, src.c_str(), dest.c_str(), (uint64_t)size,
                                                     job->settings.transfer_retries);
            }

            // Some clients report success after an aborted transfer, so the
            // cancel flag decides before the result is looked at.
            if (Activities::Stopped())
                return false;

            if (ret != 1)
            {
                if (!Activities::Stopped())
                    *failed += src + ",";
                return false;
            }

            *loaded += (uint64_t)size;
            UpdateTransfer(job->id, *loaded, job->total, BaseName(src));
            return true;
        }

        // Small files (or servers without range support) download straight to
        // the destination; a failed attempt leaves nothing behind.
        if (client->Get(dest, src) == 0)
        {
            FS::Rm(dest);
            if (!Activities::Stopped())
                *failed += src + ",";
            return false;
        }
        if (size > 0)
            *loaded += (uint64_t)size;
        UpdateTransfer(job->id, *loaded, job->total, BaseName(src));
        return true;
    }

    void *CopyJobThread(void *argp)
    {
        CopyJob *job = static_cast<CopyJob *>(argp);
        std::string failed_items;
        uint64_t loaded = 0;

        // The async job is a web-origin activity; UpdateTransfer also feeds
        // the tracker through the id stored below, so both UIs see the same
        // progress and either can cancel it.
        Activities::Guard activity(ACTIVITY_COPY,
                                   job->to_remote ? STR_UPLOADING : STR_DOWNLOADING,
                                   ACTIVITY_WEB, ACTIVITY_REMOTE);
        {
            pthread_mutex_lock(&g_transfer_mutex);
            std::map<std::string, WebTransfer>::iterator it = g_transfers.find(job->id);
            if (it != g_transfers.end())
                it->second.activity_id = activity.id;
            pthread_mutex_unlock(&g_transfer_mutex);
        }

        std::shared_ptr<RemoteClient> held = RemotePool::AcquireShared(job->settings);
        RemoteClient *client = held.get();
        if (client == nullptr)
        {
            activity.fail("Could not connect");
            FinishTransfer(job->id, 2, "Could not connect");
            delete job;
            return nullptr;
        }

        // Total size up front so the progress bar has an extent.
        for (size_t i = 0; i < job->items.size(); i++)
        {
            const CopyItem &item = job->items[i];
            Activities::Item(activity.id, item.path);
            if (job->to_remote)
            {
                if (item.is_dir)
                    job->total += LocalTreeSize(item.path, job->skip);
                else
                {
                    const int64_t size = FS::GetSize(item.path);
                    if (size > 0)
                        job->total += (uint64_t)size;
                }
            }
            else
            {
                if (item.is_dir)
                    job->total += RemoteTreeSize(client, item.path, job->skip);
                else
                {
                    int64_t size = 0;
                    if (client->Size(item.path, &size) && size > 0)
                        job->total += (uint64_t)size;
                }
            }
        }
        UpdateTransfer(job->id, 0, job->total, "");

        for (size_t i = 0; i < job->items.size(); i++)
        {
            if (Activities::Stopped())
                break;

            const CopyItem &item = job->items[i];
            std::string target = job->dest;
            if (!target.empty() && target[target.size() - 1] != '/')
                target += "/";
            target += BaseName(item.path);

            if (job->to_remote)
                CopyLocalToRemoteJob(client, job, item.path, target, &loaded, &failed_items);
            else
                CopyRemoteToLocalJob(client, job, item.path, target, item.is_dir, &loaded, &failed_items);
        }

        if (Activities::Stopped())
        {
            // The Guard's destructor records CANCELLED.
            FinishTransfer(job->id, 3, "Cancelled");
        }
        else if (!failed_items.empty())
        {
            activity.fail("Failed: " + failed_items);
            FinishTransfer(job->id, 2, "Failed: " + failed_items);
        }
        else
            FinishTransfer(job->id, 1, "");

        delete job;
        return nullptr;
    }

    // POST /__remote__/copy_from_local — {site?,items,dest,overwrite,skip}:
    // async local→remote copy. When !overwrite, destination conflicts are
    // probed first and answered as {id:"",conflicts:[targetPaths]} without
    // starting a job; otherwise a worker thread starts and the response is
    // {id,conflicts:[]}. The UI polls /__local__/transfer?id= every 400 ms
    // until the state leaves "running".
    enum MHD_Result HandleRemoteCopyFromLocal(struct MHD_Connection *connection, json_object *body)
    {
        json_object *items = JsonGet(body, "items");
        const char *dest = JsonStr(body, "dest");
        if (items == nullptr || json_object_get_type(items) != json_type_array || dest == nullptr)
            return BadRequest(connection, "Required items and dest parameters missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        if (!site.found)
            return Failed(connection, MHD_HTTP_OK, "Unknown site");

        const bool overwrite = JsonBool(body, "overwrite");

        std::vector<CopyItem> copy_items;
        ParseCopyItems(items, &copy_items);

        std::set<std::string> skip;
        json_object *skip_obj = JsonGet(body, "skip");
        if (skip_obj != nullptr && json_object_get_type(skip_obj) == json_type_array)
        {
            const size_t skip_count = json_object_array_length(skip_obj);
            for (size_t i = 0; i < skip_count; i++)
            {
                const char *skipped = json_object_get_string(json_object_array_get_idx(skip_obj, i));
                if (skipped != nullptr)
                    skip.insert(skipped);
            }
        }

        if (!overwrite)
        {
            std::shared_ptr<RemoteClient> held;
            RemoteClient *client = AcquireRemoteClient(connection, site, &held);
            if (client == nullptr)
                return MHD_YES; // error already queued

            json_object *conflicts = json_object_new_array();
            for (size_t i = 0; i < copy_items.size(); i++)
            {
                std::string target = dest;
                if (!target.empty() && target[target.size() - 1] != '/')
                    target += "/";
                target += BaseName(copy_items[i].path);
                ProbeLocalConflicts(client, copy_items[i].path, target, conflicts);
            }

            if (json_object_array_length(conflicts) > 0)
            {
                json_object *result = json_object_new_object();
                json_object_object_add(result, "id", json_object_new_string(""));
                json_object_object_add(result, "conflicts", conflicts); // ownership transferred
                const char *str = json_object_to_json_string(result);
                enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
                json_object_put(result);
                return ret;
            }
            json_object_put(conflicts);
        }

        CopyJob *job = new CopyJob();
        job->id = NewTransferId();
        job->dest = dest;
        job->items = copy_items;
        job->skip = skip;
        job->settings = site.settings;

        pthread_t tid;
        if (pthread_create(&tid, nullptr, CopyJobThread, job) != 0)
        {
            FinishTransfer(job->id, 2, "Could not start the copy");
            delete job;
            return Failed(connection, MHD_HTTP_OK, "Could not start the copy");
        }
        pthread_detach(tid);

        json_object *result = json_object_new_object();
        json_object_object_add(result, "id", json_object_new_string(job->id.c_str()));
        json_object_object_add(result, "conflicts", json_object_new_array());
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // ---------- /__local__/ M6: copy_from_remote, download_url ----------

    // POST /__local__/copy_from_remote — {site?,items,dest,overwrite,skip}:
    // async remote→local copy (same job/tracker shape as copy_from_local,
    // reversed). Dispatched outside the request mutex because the conflict
    // probe does remote I/O.
    enum MHD_Result HandleLocalCopyFromRemote(struct MHD_Connection *connection, json_object *body)
    {
        json_object *items = JsonGet(body, "items");
        const char *dest = JsonStr(body, "dest");
        if (items == nullptr || json_object_get_type(items) != json_type_array || dest == nullptr)
            return BadRequest(connection, "Required items and dest parameters missing");

        const SiteSnapshot site = SnapshotSite(JsonStr(body, "site"));
        if (!site.found)
            return Failed(connection, MHD_HTTP_OK, "Unknown site");

        const bool overwrite = JsonBool(body, "overwrite");

        std::vector<CopyItem> copy_items;
        ParseCopyItems(items, &copy_items);

        std::set<std::string> skip;
        json_object *skip_obj = JsonGet(body, "skip");
        if (skip_obj != nullptr && json_object_get_type(skip_obj) == json_type_array)
        {
            const size_t skip_count = json_object_array_length(skip_obj);
            for (size_t i = 0; i < skip_count; i++)
            {
                const char *skipped = json_object_get_string(json_object_array_get_idx(skip_obj, i));
                if (skipped != nullptr)
                    skip.insert(skipped);
            }
        }

        if (!overwrite)
        {
            std::shared_ptr<RemoteClient> held;
            RemoteClient *client = AcquireRemoteClient(connection, site, &held);
            if (client == nullptr)
                return MHD_YES; // error already queued

            json_object *conflicts = json_object_new_array();
            for (size_t i = 0; i < copy_items.size(); i++)
            {
                std::string target = dest;
                if (!target.empty() && target[target.size() - 1] != '/')
                    target += "/";
                target += BaseName(copy_items[i].path);
                ProbeRemoteConflicts(client, copy_items[i].path, target, copy_items[i].is_dir, conflicts);
            }

            if (json_object_array_length(conflicts) > 0)
            {
                json_object *result = json_object_new_object();
                json_object_object_add(result, "id", json_object_new_string(""));
                json_object_object_add(result, "conflicts", conflicts); // ownership transferred
                const char *str = json_object_to_json_string(result);
                enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
                json_object_put(result);
                return ret;
            }
            json_object_put(conflicts);
        }

        CopyJob *job = new CopyJob();
        job->id = NewTransferId();
        job->dest = dest;
        job->items = copy_items;
        job->skip = skip;
        job->settings = site.settings;
        job->to_remote = false;

        pthread_t tid;
        if (pthread_create(&tid, nullptr, CopyJobThread, job) != 0)
        {
            FinishTransfer(job->id, 2, "Could not start the copy");
            delete job;
            return Failed(connection, MHD_HTTP_OK, "Could not start the copy");
        }
        pthread_detach(tid);

        json_object *result = json_object_new_object();
        json_object_object_add(result, "id", json_object_new_string(job->id.c_str()));
        json_object_object_add(result, "conflicts", json_object_new_array());
        const char *str = json_object_to_json_string(result);
        enum MHD_Result ret = SendJson(connection, MHD_HTTP_OK, str);
        json_object_put(result);
        return ret;
    }

    // Splits a plain HTTP(S) URL into the base client's host part and the
    // request path. False when the URL is not http/https or has no path.
    bool SplitHttpUrl(const std::string &url, std::string *host, std::string *path)
    {
        const bool http = url.compare(0, 7, "http://") == 0;
        const bool https = url.compare(0, 8, "https://") == 0;
        if (!http && !https)
            return false;

        const size_t scheme_pos = url.find("://");
        if (scheme_pos == std::string::npos)
            return false;
        const size_t root_pos = url.find("/", scheme_pos + 3);
        if (root_pos == std::string::npos)
            return false;
        *host = url.substr(0, root_pos);
        *path = url.substr(root_pos);
        return true;
    }

    // Worker for a plain-URL download (the UI's download_url dialog): splits
    // the URL, downloads it to dest, retrying on failure. Runs detached
    // because a large file must not block the HTTP thread.
    struct UrlDownloadJob
    {
        std::string url;
        std::string dest;
        int retries = DEFAULT_TRANSFER_RETRIES;
    };

    void *UrlDownloadThread(void *argp)
    {
        UrlDownloadJob *job = static_cast<UrlDownloadJob *>(argp);

        // Web-origin download. The BaseClient progress callback feeds the
        // tracker through ProgressCurrent; CHTTPClient does not poll the stop
        // flag mid-transfer, so cancellation takes effect between retries.
        Activities::Guard activity(ACTIVITY_DOWNLOAD, STR_DOWNLOADING, ACTIVITY_WEB, ACTIVITY_LOCAL);

        std::string host;
        std::string path;
        if (SplitHttpUrl(job->url, &host, &path))
        {
            bool ok = false;
            for (int attempt = 0; attempt <= job->retries; attempt++)
            {
                if (Activities::Stopped())
                    break;

                BaseClient client;
                if (client.Connect(host, "", "") && client.Get(job->dest, path) != 0)
                {
                    ok = true;
                    break;
                }
            }

            if (!ok && !Activities::Stopped())
                activity.fail("Failed to download");
        }

        delete job;
        return nullptr;
    }

    // POST /__local__/download_url — {url,dest,use_alldebrid,use_realdebrid,
    // retries?,num_of_threads?}: downloads a plain HTTP(S) URL to the local
    // file `dest` (the UI sends the full target path). PS3 has no debrid and
    // no parallel URL downloader, so those options are ignored and the
    // download runs detached (the UI does not poll a transfer for it); the
    // worker is registered as a web-origin activity, cancellable between
    // retries.
    enum MHD_Result HandleDownloadUrl(struct MHD_Connection *connection, json_object *body)
    {
        const char *url = JsonStr(body, "url");
        const char *dest = JsonStr(body, "dest");
        if (url == nullptr || dest == nullptr)
            return BadRequest(connection, "Required url, dest parameter missing");

        std::string host;
        std::string path;
        if (!SplitHttpUrl(url, &host, &path))
            return Failed(connection, MHD_HTTP_OK, "Invalid URL");

        UrlDownloadJob *job = new UrlDownloadJob();
        job->url = url;
        job->dest = dest;

        json_object *retries_obj = JsonGet(body, "retries");
        if (retries_obj != nullptr)
        {
            const int retries = json_object_get_int(retries_obj);
            job->retries = retries < 0 ? 0 : (retries > 20 ? 20 : retries);
        }

        pthread_t tid;
        if (pthread_create(&tid, nullptr, UrlDownloadThread, job) != 0)
        {
            delete job;
            return Failed(connection, MHD_HTTP_OK, "Failed to download");
        }
        pthread_detach(tid);

        return Success(connection);
    }

    enum MHD_Result HandleRemoteGet(struct MHD_Connection *connection, const char *url)
    {
        if (strcmp(url, "/__remote__/pkg_icon") == 0)
            return HandleRemotePkgIcon(connection);
        // /__remote__/download was removed (decision 2026-12-25) together
        // with its R0 streaming machinery; unknown paths stay 404 instead of
        // falling through to the web assets.
        return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");
    }

    enum MHD_Result HandleRemotePost(struct MHD_Connection *connection, const char *url, json_object *body)
    {
        if (strcmp(url, "/__remote__/list") == 0)
            return HandleRemoteList(connection, body);
        if (strcmp(url, "/__remote__/disconnect") == 0)
            return HandleRemoteDisconnect(connection, body);
        if (strcmp(url, "/__remote__/mkdir") == 0)
            return HandleRemoteMkdir(connection, body);
        if (strcmp(url, "/__remote__/rename") == 0)
            return HandleRemoteRename(connection, body);
        if (strcmp(url, "/__remote__/remove") == 0)
            return HandleRemoteRemove(connection, body);
        if (strcmp(url, "/__remote__/newfile") == 0)
            return HandleRemoteNewFile(connection, body);
        if (strcmp(url, "/__remote__/getContent") == 0)
            return HandleRemoteGetContent(connection, body);
        if (strcmp(url, "/__remote__/edit") == 0)
            return HandleRemoteEdit(connection, body);
        if (strcmp(url, "/__remote__/copy") == 0)
            return HandleRemoteCopy(connection, body);
        if (strcmp(url, "/__remote__/move") == 0)
            return HandleRemoteMove(connection, body);
        if (strcmp(url, "/__remote__/extract") == 0)
            return HandleRemoteExtract(connection, body);
        if (strcmp(url, "/__remote__/pkg_info") == 0)
            return HandleRemotePkgInfo(connection, body);
        if (strcmp(url, "/__remote__/install_pkg") == 0)
            return HandleRemoteInstallPkg(connection, body);
        if (strcmp(url, "/__remote__/copy_from_local") == 0)
            return HandleRemoteCopyFromLocal(connection, body);
        return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");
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

        // ---- /__local__/ API (GET side) ----
        // The catch-all 404 keeps unknown API paths out of the web-asset tree.
        if (strncmp(url, "/__local__/", 11) == 0)
        {
            // The sign-in helpers stay open; everything else needs a session
            // once a web password is set.
            if (strcmp(url, "/__local__/auth") != 0 &&
                strcmp(url, "/__local__/lang") != 0 &&
                !WebRequestAuthorized(connection))
                return Unauthorized(connection);

            if (strcmp(url, "/__local__/auth") == 0)
                return HandleAuth(connection);
            if (strcmp(url, "/__local__/lang") == 0)
                return HandleLang(connection);
            if (strcmp(url, "/__local__/settings") == 0)
                return HandleGetSettings(connection);
            if (strcmp(url, "/__local__/servers") == 0)
                return HandleServers(connection);
            if (strcmp(url, "/__local__/favorites") == 0)
                return HandleFavorites(connection);
            if (strcmp(url, "/__local__/downloadFile") == 0)
                return HandleDownloadFile(connection);
            if (strcmp(url, "/__local__/downloadMultiple") == 0)
                return HandleDownloadMultiple(connection);
            if (strcmp(url, "/__local__/uploadResumeSize") == 0)
                return HandleUploadResumeSize(connection);
            if (strcmp(url, "/__local__/pkg_icon") == 0)
                return HandlePkgIcon(connection);
            if (strcmp(url, "/__local__/activities") == 0)
                // Bare array (PS4 shape); the UI reads it directly.
                return HandleActivities(connection);
            if (strcmp(url, "/__local__/transfer") == 0)
                return HandleTransfer(connection);
            return SendText(connection, MHD_HTTP_NOT_FOUND, "Not Found", "text/plain");
        }

        // ---- /__remote__/ API (GET side) ----
        // R2 serves pkg_icon; download is out of scope. Unknown paths inside
        // the prefix stay 404 instead of falling through to the web assets.
        if (strncmp(url, "/__remote__/", 11) == 0)
        {
            if (!WebRequestAuthorized(connection))
                return Unauthorized(connection);
            return HandleRemoteGet(connection, url);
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

    // POST: dispatch a /__local__/ or /__remote__/ endpoint once the body has
    // been accumulated.
    enum MHD_Result HandlePost(struct MHD_Connection *connection, const char *url, json_object *body)
    {
        // Remote handlers do network I/O that can run for minutes (copy/move/
        // remove/extract/install); holding the global request mutex across it
        // would block every local POST (REMOTE_ENDPOINTS_PLAN §5.1), so they
        // dispatch outside it and synchronize on their own state instead.
        if (strncmp(url, "/__remote__/", 11) == 0)
        {
            enum MHD_Result ret = HandleRemotePost(connection, url, body);
            json_object_put(body);
            return ret;
        }

        // M6 local endpoints that do network I/O (or start async jobs)
        // dispatch outside the request mutex too: copy_from_remote's conflict
        // probe reads the remote tree, and download_url spawns a detached
        // worker.
        if (strcmp(url, "/__local__/copy_from_remote") == 0)
        {
            enum MHD_Result ret = HandleLocalCopyFromRemote(connection, body);
            json_object_put(body);
            return ret;
        }
        if (strcmp(url, "/__local__/download_url") == 0)
        {
            enum MHD_Result ret = HandleDownloadUrl(connection, body);
            json_object_put(body);
            return ret;
        }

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
        // ---- M2: settings, sites, favorites (§4.1) ----
        else if (strcmp(url, "/__local__/settings") == 0)
            ret = HandleSaveSettings(connection, body);
        else if (strcmp(url, "/__local__/server") == 0)
            ret = HandleSaveServer(connection, body);
        else if (strcmp(url, "/__local__/server/select") == 0)
            ret = HandleSelectServer(connection, body);
        else if (strcmp(url, "/__local__/favorites/save") == 0)
            ret = HandleSaveFavorite(connection, body);
        else if (strcmp(url, "/__local__/favorites/remove") == 0)
            ret = HandleRemoveFavorite(connection, body);
        // ---- M4: package & archive operations (§4.3) ----
        else if (strcmp(url, "/__local__/install") == 0)
            ret = HandleInstall(connection, body);
        else if (strcmp(url, "/__local__/pkg_info") == 0)
            ret = HandlePkgInfo(connection, body);
        else if (strcmp(url, "/__local__/compress") == 0)
            ret = HandleCompress(connection, body);
        else if (strcmp(url, "/__local__/extract") == 0)
            ret = HandleExtract(connection, body);
        // ---- web auth ----
        else if (strcmp(url, "/__local__/login") == 0)
            ret = HandleLogin(connection, body);
        else if (strcmp(url, "/__local__/logout") == 0)
            ret = HandleLogout(connection);
        // ---- activities (Phase 4): real tracker endpoints ----
        else if (strcmp(url, "/__local__/activities/cancel") == 0)
            ret = HandleActivitiesCancel(connection, body);
        else if (strcmp(url, "/__local__/activities/clear") == 0)
            ret = HandleActivitiesClear(connection);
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
        // when the request is complete (*con_cls set, no data left). JSON
        // bodies accumulate and dispatch on the final call; the upload route
        // streams its body straight to disk through the parser instead.
        RequestState *state = static_cast<RequestState *>(*con_cls);
        if (state == nullptr)
        {
            // Gate before accepting the body: uploads stream outside
            // HandlePost, and an unauthorized client should not get us to
            // read its payload at all.
            bool public_post = strcmp(url, "/__local__/login") == 0 ||
                               strcmp(url, "/__local__/logout") == 0;
            if (!public_post && !WebRequestAuthorized(connection))
                return Unauthorized(connection);

            state = new RequestState();
            *con_cls = state;
            if (strcmp(url, "/__local__/upload") == 0)
                UploadInit(&state->upload, connection);
            return MHD_YES; // ask libmicrohttpd to keep sending the body
        }

        if (*upload_data_size != 0)
        {
            if (strcmp(url, "/__local__/upload") == 0)
                UploadFeed(&state->upload, upload_data, *upload_data_size);
            else if (state->body.size() < kMaxBodySize)
            {
                const size_t room = kMaxBodySize - state->body.size();
                const size_t take = (*upload_data_size < room) ? *upload_data_size : room;
                state->body.append(upload_data, take);
            }
            *upload_data_size = 0; // consumed
            return MHD_YES;
        }

        // Final call: the body is complete. Uploads are multipart/form-data,
        // not JSON, so they skip the tokener and the HandlePost dispatch.
        if (strcmp(url, "/__local__/upload") == 0)
            return HandleUploadFinal(connection, &state->upload);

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
