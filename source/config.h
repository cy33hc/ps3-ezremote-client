#ifndef LAUNCHER_CONFIG_H
#define LAUNCHER_CONFIG_H

#include <string>
#include <vector>
#include <string>
#include <algorithm>
#include <map>
#include <set>

#include "clients/remote_client.h"

#define APP_FOLDER "/dev_hdd0/game/RMTC00001/USRDIR"
#define APP_FONTS_DIR APP_FOLDER "/fonts"
#define APP_LANGS_DIR APP_FOLDER "/langs"
// The web UI build emits into pkgfiles/USRDIR/web, which becomes the HTTP server's web assets directory.
#define WEB_ASSETS_DIR APP_FOLDER "/web"

#define APP_ID "ezremote-client"
#define DATA_PATH "/dev_hdd0/tmp/" APP_ID
#define CONFIG_INI_FILE DATA_PATH "/config.ini"
#define COOKIE_FILE DATA_PATH "/cookies.txt"
#define TMP_EDITOR_FILE DATA_PATH "/tmp_editor.txt"
#define TMP_SFO_PATH DATA_PATH "/tmp_pkg.sfo"
#define TMP_ICON_PATH DATA_PATH "/tmp_icon.png"
#define TMP_FOLDER_PATH DATA_PATH "/tmp"
#define CACERT_FILE APP_FOLDER "/certs/cacert.pem"

#define PKG_RAP_FOLDER "/dev_hdd0/exdata"
#define PKG_QUEUE_FOLDER "/dev_hdd0/vsh/task"
#define PKG_INSTALL_FOLDER "/dev_hdd0/vsh/game_pkg"

#define CONFIG_GLOBAL "Global"

#define CONFIG_SHOW_HIDDEN_FILES "show_hidden_files"
#define CONFIG_SHOW_ACTIVITY_DIALOG "show_activity_dialog"
#define CONFIG_PS3_ACCOUNT "ps3_account"

#define CONFIG_REMOTE_SERVER_NAME "remote_server_name"
#define CONFIG_REMOTE_SERVER_URL "remote_server_url"
#define CONFIG_REMOTE_SERVER_USER "remote_server_user"
#define CONFIG_REMOTE_SERVER_PASSWORD "remote_server_password"
#define CONFIG_REMOTE_SERVER_HTTP_PORT "remote_server_http_port"
#define CONFIG_REMOTE_HTTP_SERVER_TYPE "remote_server_http_server_type"
#define CONFIG_REMOTE_DEFAULT_DIRECTORY "remote_server_default_directory"
#define CONFIG_ENABLE_BACKGROUND_DOWNLOAD "remote_server_enable_background_download"

#define CONFIG_HTTP_SERVER "HttpServer"
#define CONFIG_HTTP_SERVER_COMPRESSED_FILE_PATH "compressed_files_path"
#define CONFIG_HTTP_SERVER_WEB_PASSWORD "web_password"

// Debrid API keys, stored encrypted under [Global] like the site passwords.
#define CONFIG_ALLDEBRID_API_KEY "alldebrid_api_key"
#define CONFIG_REALDEBRID_API_KEY "realdebrid_api_key"

#define CONFIG_VERSION "config_version"
#define CONFIG_VERSION_NUM 1

#define CONFIG_MAX_EDIT_FILE_SIZE "max_edit_file_size"

#define CONFIG_LAST_SITE "last_site"
#define CONFIG_WEB_LAST_SITE "web_last_site"

#define CONFIG_LOCAL_DIRECTORY "local_directory"
#define CONFIG_TMP_FOLDER_PATH "temp_folder"

#define CONFIG_LANGUAGE "language"

#define CONFIG_RESUME_FILE_SIZE "resume_file_size"
#define CONFIG_TRANSFER_RETRIES "transfer_retries"
#define CONFIG_PARALLEL_DOWNLOAD_THREADS "parallel_download_threads"
#define DEFAULT_RESUME_FILE_SIZE (100 * 1024 * 1024)
#define DEFAULT_TRANSFER_RETRIES 3
#define DEFAULT_PARALLEL_DOWNLOAD_THREADS 2
#define POOL_MAX_CHECKED_OUT 15
#define POOL_MAX_PER_SITE POOL_MAX_CHECKED_OUT
#define MAX_PARALLEL_DOWNLOAD_THREADS 6

#define CONFIG_FAVORITE_URLS "favorite_urls"
#define MAX_FAVORITE_URLS 30

#define HTTP_SERVER_APACHE "Apache"
#define HTTP_SERVER_MS_IIS "Microsoft IIS"
#define HTTP_SERVER_NGINX "Nginx"
#define HTTP_SERVER_NPX_SERVE "Serve"
#define HTTP_SERVER_RCLONE "RClone"
#define HTTP_SERVER_ARCHIVEORG "Archive.org"
#define HTTP_SERVER_MYRIENT "Myrient"
#define HTTP_SERVER_GITHUB "Github"

#define MAX_EDIT_FILE_SIZE 32768

struct RemoteSettings
{
    char site_name[32];
    char server[256];
    char username[33];
    char password[128];
    ClientType type;
    uint32_t supported_actions;
    char http_server_type[24];
    char default_directory[256];
    bool enable_bd;
    int parallel_download_threads;
    int resume_file_size;
    int transfer_retries;
};

struct PackageUrlInfo
{
    char url[512];
    char username[33];
    char password[25];
};

struct PS3Account
{
    char account_id[12];
    char username[128];
    char home_dir[64];
};

extern std::vector<std::string> sites;
extern std::vector<std::string> http_servers;
extern std::set<std::string> text_file_extensions;
extern std::set<std::string> image_file_extensions;
extern std::map<std::string, RemoteSettings> site_settings;
extern char favorite_urls[MAX_FAVORITE_URLS][512];
extern char local_directory[255];
extern char remote_directory[255];
extern char app_ver[6];
extern char last_site[32];
extern char web_last_site[32];
extern char display_site[32];
extern std::vector<std::string> langs;
extern char language[128];
extern RemoteSettings *remote_settings;
extern RemoteClient *remoteclient;
extern PackageUrlInfo install_pkg_url;
extern int max_edit_file_size;
extern unsigned char cipher_key[32];
extern unsigned char cipher_iv[16];
extern bool show_hidden_files;
extern char temp_folder[256];
// Debrid API keys: decrypted in memory, encrypted in config.ini.
extern char alldebrid_api_key[64];
extern char realdebrid_api_key[64];
extern bool show_hidden_files;
extern bool show_activity_dialog;
extern std::map<std::string, PS3Account> ps3_accounts;
extern PS3Account *selected_ps3account;

namespace CONFIG
{
    void LoadConfig();
    void SaveConfig();
    void SaveGlobalConfig();
    void SaveLocalDirecotry(const std::string &path);
    void SaveSiteConfig(const std::string &site);
    void SaveLastSite(const std::string &site);
    void SaveWebSite(const std::string &site);
    void SaveFavoriteUrl(int index, char *url);
    void SetClientType(RemoteSettings *settings);

    // Web UI password stored encrypted in [HttpServer]; the HTTP server owns the runtime copy.
    std::string GetWebPassword();
    void SetWebPassword(const std::string &plain);
}
#endif
