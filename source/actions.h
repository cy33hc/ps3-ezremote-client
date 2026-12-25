#ifndef ACTIONS_H
#define ACTIONS_H

#include "common.h"
#include "pkg_header.h"

extern "C" {
#include <pthread.h>
}

struct RemoteSettings;
class RemoteClient;

#define CONFIRM_NONE -1
#define CONFIRM_WAIT 0
#define CONFIRM_YES 1
#define CONFIRM_NO 2
#define CONFIRM_ALL 3
#define CONFIRM_CANCEL 4

// Which confirm dialog is waiting: a plain yes/no, or the overwrite prompt
// with its extra "always overwrite" and "cancel" answers.
#define CONFIRM_KIND_YESNO 0
#define CONFIRM_KIND_OVERWRITE 1

#ifdef __cplusplus
	extern "C" {
#endif

enum ACTIONS
{
    ACTION_NONE = 0,
    ACTION_UPLOAD,
    ACTION_DOWNLOAD,
    ACTION_DELETE_LOCAL,
    ACTION_DELETE_REMOTE,
    ACTION_RENAME_LOCAL,
    ACTION_RENAME_REMOTE,
    ACTION_NEW_LOCAL_FOLDER,
    ACTION_NEW_REMOTE_FOLDER,
    ACTION_CHANGE_LOCAL_DIRECTORY,
    ACTION_CHANGE_REMOTE_DIRECTORY,
    ACTION_APPLY_LOCAL_FILTER,
    ACTION_APPLY_REMOTE_FILTER,
    ACTION_REFRESH_LOCAL_FILES,
    ACTION_REFRESH_REMOTE_FILES,
    ACTION_SHOW_LOCAL_PROPERTIES,
    ACTION_SHOW_REMOTE_PROPERTIES,
    ACTION_LOCAL_SELECT_ALL,
    ACTION_REMOTE_SELECT_ALL,
    ACTION_LOCAL_CLEAR_ALL,
    ACTION_REMOTE_CLEAR_ALL,
    ACTION_CONNECT,
    ACTION_DISCONNECT,
    ACTION_DISCONNECT_AND_EXIT,
    ACTION_INSTALL_REMOTE_PKG,
    ACTION_INSTALL_LOCAL_PKG,
    ACTION_INSTALL_URL_PKG,
    ACTION_EXTRACT_LOCAL_ZIP,
    ACTION_CREATE_LOCAL_ZIP,
    ACTION_LOCAL_CUT,
    ACTION_LOCAL_COPY,
    ACTION_LOCAL_PASTE,
    ACTION_LOCAL_EDIT,
    ACTION_REMOTE_CUT,
    ACTION_REMOTE_COPY,
    ACTION_REMOTE_PASTE,
    ACTION_REMOTE_EDIT,
    ACTION_NEW_LOCAL_FILE,
    ACTION_NEW_REMOTE_FILE,
    ACTION_SET_DEFAULT_LOCAL_FOLDER,
    ACTION_SET_DEFAULT_REMOTE_FOLDER,
    ACTION_VIEW_LOCAL_IMAGE,
    ACTION_VIEW_REMOTE_IMAGE,
    ACTION_VIEW_LOCAL_PKG,
    ACTION_VIEW_REMOTE_PKG,
    ACTION_EXTRACT_REMOTE_ZIP,
    ACTION_APPLY_REMOTE_NATIVE_FILTER,
};

enum OverWriteType
{
    OVERWRITE_NONE = 0,
    OVERWRITE_PROMPT,
    OVERWRITE_ALL
};

static pthread_t bk_activity_thid;
static pthread_t ftp_keep_alive_thid;

namespace Actions
{

    // Progress hook for parallel partitioned downloads: called with the
    // aggregate landed byte count as pieces land.
    typedef void (*ParallelProgressFn)(void *arg, uint64_t landed);

    // Creates the client that matches a site's URL scheme, without connecting.
    RemoteClient *CreateRemoteClient(RemoteSettings *settings);

    void RefreshLocalFiles(bool apply_filter);
    void RefreshRemoteFiles(bool apply_filter);
    void HandleChangeLocalDirectory(const DirEntry entry);
    void HandleChangeRemoteDirectory(const DirEntry entry);
    void HandleRefreshLocalFiles();
    void HandleRefreshRemoteFiles();
    void CreateNewLocalFolder(char *new_folder);
    void CreateNewRemoteFolder(char *new_folder);
    void RenameLocalFolder(const char *old_path, const char *new_path);
    void RenameRemoteFolder(const char *old_path, const char *new_path);
    void *DeleteSelectedLocalFilesThread(void *argp);
    void DeleteSelectedLocalFiles();
    void *DeleteSelectedRemotesFilesThread(void *argp);
    void DeleteSelectedRemotesFiles();
    void *UploadFilesThread(void *argp);
    void UploadFiles();
    void *DownloadFilesThread(void *argp);
    void DownloadFiles();
    // Resumable download entry points shared with the web server (web copy
    // jobs). Both keep the "<dest>.part" resume semantics of the native UI;
    // the web passes its own pooled connection and site settings so a worker
    // never connects to the wrong site. DownloadFileParallel splits the file
    // into partitions streamed over pooled connections to `settings`, with an
    // optional caller-side progress hook; DownloadFileResumable is the
    // single-stream fallback.
    int DownloadFileResumable(RemoteClient *client, const char *src, const char *dest, uint64_t total_size, int retries);
    int DownloadFileParallel(const RemoteSettings *settings, RemoteClient *client, const char *src, const char *dest,
                             uint64_t total_size, ParallelProgressFn progress_fn, void *progress_arg);
    void Connect();
    void Disconnect();
    void SelectAllLocalFiles();
    void SelectAllRemoteFiles();
    void *InstallRemotePkgsThread(void *argp);
    void InstallRemotePkgs();
    void *InstallLocalPkgsThread(void *argp);
    void InstallLocalPkgs();
    void *KeepAliveThread(void *argp);
    void *ExtractZipThread(void *argp);
    void ExtractLocalZips();
    void *ExtractRemoteZipThread(void *argp);
    void ExtractRemoteZips();
    void *MakeZipThread(void *argp);
    void MakeLocalZip();
    void *MoveLocalFilesThread(void *argp);
    void MoveLocalFiles();
    void *CopyLocalFilesThread(void *argp);
    void CopyLocalFiles();
    void *MoveRemoteFilesThread(void *argp);
    void MoveRemoteFiles();
    void *CopyRemoteFilesThread(void *argp);
    void CopyRemoteFiles();
    // int DownloadAndInstallPkg(const std::string &filename, pkg_header *header);
    void CreateLocalFile(char *filename);
    void CreateRemoteFile(char *filename);

    // Client-parameterized remote tree operations for worker threads that
    // must not touch RemotePool::CurrentClient() or the native activity
    // globals (the web HTTP handlers). DeleteRemoteTree empties a folder
    // bottom-up; CopyRemoteTree mirrors a remote tree through local staging
    // files (only WebDAV has a server-side Copy); CopyLocalToRemoteTree
    // uploads a local tree (the async copy_from_local job). All return false
    // on the first failure and leave the tree partially done.
    bool DeleteRemoteTree(RemoteClient *client, const std::string &path, int depth = 0);
    bool CopyRemoteTree(RemoteClient *client, const std::string &src, const std::string &dest, bool is_dir, int depth = 0);
    bool CopyLocalToRemoteTree(RemoteClient *client, const std::string &src, const std::string &dest, bool is_dir, int depth = 0);

    // Downloads a remote PKG and installs it locally (web install_pkg).
    // Synchronous on purpose: the caller owns the client. Mirrors the native
    // DownloadAndInstallPkg without its activity/progress globals.
    int InstallPkgByDownload(RemoteClient *client, const std::string &path, PKGHeader *header);
}

#ifdef __cplusplus
	}
#endif

#endif
