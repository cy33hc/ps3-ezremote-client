#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/thread.h>
#include <sys/systime.h>
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>
extern "C" {
#include <pthread.h>
}
#include <atomic>
#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>
#include "activity.h"
#include "clients/apache.h"
#include "clients/archiveorg.h"
#include "clients/ftpclient.h"
#include "clients/github.h"
#include "clients/iis.h"
#include "clients/myrient.h"
#include "clients/nfsclient.h"
#include "clients/nginx.h"
#include "clients/npxserve.h"
#include "clients/remote_client.h"
#include "clients/rclone.h"
#include "clients/smbclient.h"
#include "clients/webdav.h"
#include "common.h"
#include "fs.h"
#include "config.h"
#include "windows.h"
#include "util.h"
#include "lang.h"
#include "installer.h"
#include "pkg_header.h"
#include "actions.h"
#include "zip_util.h"
#include "remote_pool.h"

#define PARALLEL_DOWNLOAD_CHUNK_SIZE (2 * 1024 * 1024)
// Pieces in flight (queued, waiting to be written to disk) are capped at this
// many chunks. Each worker additionally holds one staging buffer, so download
// memory stays bounded no matter how large the file is.
#define PARALLEL_DOWNLOAD_QUEUE_CHUNKS (2 * MAX_PARALLEL_DOWNLOAD_THREADS)

// Resume sidecar format. The version, partition count and file size must all
// match the current configuration, otherwise the sidecar - and the part file -
// is discarded and the download starts over. Its presence also marks the part
// file as a parallel-download leftover: a parallel run always writes one, so a
// part file without a sidecar is a contiguous prefix from a single-stream run
// and can seed a parallel run with a different thread count.
#define PARALLEL_STATE_MAGIC 0x455A5044u // "EZPD"
#define PARALLEL_STATE_VERSION 1u

namespace Actions
{
    // Per-operation inputs for transfer threads, so a second operation
    // started while the first runs cannot overwrite the shared selection
    // the worker is still iterating.
    struct TransferJob
    {
        std::vector<DirEntry> files;
        std::string target;
    };

    // Per-operation inputs for archive jobs, so two extract/compress
    // operations cannot overwrite each other's destination.
    struct ArchiveJob
    {
        std::vector<DirEntry> files;
        std::string target;
    };

    // Worker-thread connection guard. Action helpers read
    // RemotePool::CurrentClient(), so a disconnect cannot invalidate the
    // client while a background operation is running.
    struct ThreadClient
    {
        std::shared_ptr<RemoteClient> held;

        ThreadClient()
        {
            if (remote_settings != nullptr)
                held = RemotePool::AcquireShared(*remote_settings);
            RemotePool::SetThreadClient(held.get());
        }

        ~ThreadClient()
        {
            RemotePool::SetThreadClient(nullptr);
        }
    };

    struct ParallelJob
    {
        const char *src;
        std::string part_path; // target of the staggered pre-allocation
        uint64_t total_size;
        uint64_t num_parts;
        uint64_t part_size;    // partition width; the last one may be smaller
        uint64_t total_landed; // bytes written to the part file so far
        uint64_t landed[MAX_PARALLEL_DOWNLOAD_THREADS]; // bytes landed per partition
        char error[256];  // first failure reason, for the status message
        // Activity of the download thread that owns this job; the worker and
        // writer threads report to it instead of their (unset) thread-local.
        uint64_t activity_id;
        int fd;           // shared part-file descriptor, opened by the caller
        int state_file;   // shared progress sidecar descriptor, -1 when unavailable
    };

    // One worker per partition. resume_at is the first byte still missing in
    // the partition (start + the landed prefix from the state sidecar).
    struct ParallelPartArg
    {
        ParallelJob *job;
        int index;
        uint64_t start;
        uint64_t end;
        uint64_t resume_at;
    };

    struct ParallelPendingChunk
    {
        uint64_t part;   // partition the piece belongs to
        uint64_t offset; // absolute file offset of the piece
        uint64_t size;
        char *data; // buffer owned by the queue
        ParallelPendingChunk *next;
    };

    // Resume sidecar: the landed prefix of every partition.
    struct ParallelState
    {
        uint32_t magic;
        uint32_t version;
        uint32_t num_parts;
        uint32_t reserved;
        uint64_t total_size; // the file this sidecar describes
        uint64_t landed[MAX_PARALLEL_DOWNLOAD_THREADS];
    };

    // Per-worker streaming context handed to the range callback.
    struct ParallelStreamCtx
    {
        ParallelJob *job;
        int part;
        uint64_t start;        // file offset the current attempt streams from
        uint64_t published;    // bytes of this attempt already queued for writing
        char *staging;         // PARALLEL_DOWNLOAD_CHUNK_SIZE buffer
        uint64_t staging_fill;
        bool aborted;          // the consumer asked to stop (cancel or abort)
    };

    static pthread_mutex_t parallel_mutex = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t parallel_progress = 0;
    static pthread_mutex_t parallel_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
    static ParallelPendingChunk *parallel_queue_head;
    static ParallelPendingChunk *parallel_queue_tail;
    static uint64_t parallel_queue_count;
    static uint64_t parallel_queue_cap;
    static std::atomic<bool> parallel_abort{false};

    // Staggered pre-allocation coordinator. The part file is only ever grown
    // (zero-filled up to a partition's start offset), never shrunk, and the
    // writer keeps allocated in step with its writes under the same lock, so
    // a late extension can never cut off bytes another thread already wrote.
    static pthread_mutex_t parallel_alloc_mutex = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t parallel_allocated;

    // How the coordinator extends the part file, decided on the first
    // extension: 0 = not probed yet, 1 = ftruncate() on the open descriptor,
    // 3 = zero-fill fallback only.
    static int parallel_extend_mode = 0;

    static char parallel_error[256];

    // Workers that have not finished yet. The writer exits when the queue is
    // empty and no worker is left to feed it, even if the file is incomplete.
    static std::atomic<int> parallel_workers_remaining{0};

    // Parallel worker/writer threads that have not finished yet. The download
    // thread polls this instead of pthread_join: PTE's pthread_join calls
    // sysThreadGetPriority and sysThreadYield in a tight loop for the whole
    // wait, which burns CPU for the entire download when the workers run.
    static std::atomic<int> parallel_threads_running{0};

    // Piece buffers are reused instead of malloc/free'd per piece. Newlib's
    // free can trim the heap, so a buffer churned per piece makes every piece
    // call the kernel memory mapper (sbrk) while the allocator lock is held,
    // which stalls the UI thread's per-frame allocations.
    static char *parallel_buffer_pool[PARALLEL_DOWNLOAD_QUEUE_CHUNKS + MAX_PARALLEL_DOWNLOAD_THREADS];
    static int parallel_buffer_pool_count = 0;

    static int FtpCallback(int64_t xfered, void *arg)
    {
        bytes_transfered = xfered;
        if (arg != nullptr)
        {
            RemoteClient *client = static_cast<RemoteClient *>(arg);
            client->SetTransferredBytes((uint64_t)xfered);
            Activities::ProgressCurrent(client->TransferredBytes(), client->TotalBytes());
        }
        return 1;
    }

    void RefreshLocalFiles(bool apply_filter)
    {
        multi_selected_local_files.clear();
        local_files.clear();
        int err;
        if (strlen(local_filter) > 0 && apply_filter)
        {
            std::vector<DirEntry> temp_files = FS::ListDir(local_directory, &err);
            std::string lower_filter = Util::ToLower(local_filter);
            for (std::vector<DirEntry>::iterator it = temp_files.begin(); it != temp_files.end();)
            {
                std::string lower_name = Util::ToLower(it->name);
                if (lower_name.find(lower_filter) != std::string::npos || it->name == "..")
                {
                    local_files.push_back(*it);
                }
                ++it;
            }
            temp_files.clear();
        }
        else
        {
            local_files = FS::ListDir(local_directory, &err);
        }
        DirEntry::Sort(local_files);
        if (err != 0)
            sprintf(status_message, "%s", lang_strings[STR_FAIL_READ_LOCAL_DIR_MSG]);
    }

    void RefreshRemoteFiles(bool apply_filter)
    {
        if (!RemotePool::CurrentClient()->Ping())
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return;
        }

        std::string strList;
        multi_selected_remote_files.clear();
        remote_files.clear();
        if (strlen(remote_filter) > 0 && apply_filter)
        {
            std::vector<DirEntry> temp_files = RemotePool::CurrentClient()->ListDir(remote_directory);
            std::string lower_filter = Util::ToLower(remote_filter);
            for (std::vector<DirEntry>::iterator it = temp_files.begin(); it != temp_files.end();)
            {
                std::string lower_name = Util::ToLower(it->name);
                if (lower_name.find(lower_filter) != std::string::npos || it->name == "..")
                {
                    remote_files.push_back(*it);
                }
                ++it;
            }
            temp_files.clear();
        }
        else
        {
            remote_files = RemotePool::CurrentClient()->ListDir(remote_directory);
        }
        DirEntry::Sort(remote_files);
    }

    void HandleChangeLocalDirectory(const DirEntry entry)
    {
        if (!entry.isDir)
            return;

        if (entry.name == "..")
        {
            std::string temp_path = entry.directory;
            if (temp_path.size() > 1)
            {
                if (temp_path.find_last_of("/") == 0)
                {
                    sprintf(local_directory, "%s", "/");
                }
                else
                {
                    sprintf(local_directory, "%s", temp_path.substr(0, temp_path.find_last_of("/")).c_str());
                }
            }
            sprintf(local_file_to_select, "%s", temp_path.substr(temp_path.find_last_of("/") + 1).c_str());
        }
        else
        {
            sprintf(local_directory, "%s", entry.path.c_str());
        }
        RefreshLocalFiles(false);
        if (entry.name != "..")
        {
            sprintf(local_file_to_select, "%s", local_files[0].name.c_str());
        }
        selected_action = ACTION_NONE;
    }

    void HandleChangeRemoteDirectory(const DirEntry entry)
    {
        if (!entry.isDir)
            return;

        if (!RemotePool::CurrentClient()->Ping())
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return;
        }

        if (entry.name == "..")
        {
            std::string temp_path = entry.directory;
            if (temp_path.size() > 1)
            {
                if (temp_path.find_last_of("/") == 0)
                {
                    sprintf(remote_directory, "%s", "/");
                }
                else
                {
                    sprintf(remote_directory, "%s", temp_path.substr(0, temp_path.find_last_of("/")).c_str());
                }
            }
            sprintf(remote_file_to_select, "%s", temp_path.substr(temp_path.find_last_of("/") + 1).c_str());
        }
        else
        {
            sprintf(remote_directory, "%s", entry.path.c_str());
        }
        RefreshRemoteFiles(false);
        if (entry.name != "..")
        {
            sprintf(remote_file_to_select, "%s", remote_files[0].name.c_str());
        }
        if (selected_action != ACTION_APPLY_REMOTE_NATIVE_FILTER)
            selected_action = ACTION_NONE;
    }

    void HandleRefreshLocalFiles()
    {
        int prev_count = local_files.size();
        RefreshLocalFiles(false);
        int new_count = local_files.size();
        if (prev_count != new_count)
        {
            sprintf(local_file_to_select, "%s", local_files[0].name.c_str());
        }
        selected_action = ACTION_NONE;
    }

    void HandleRefreshRemoteFiles()
    {
        if (RemotePool::CurrentClient() != nullptr)
        {
            int prev_count = remote_files.size();
            RefreshRemoteFiles(false);
            int new_count = remote_files.size();
            if (prev_count != new_count)
            {
                sprintf(remote_file_to_select, "%s", remote_files[0].name.c_str());
            }
        }
        if (selected_action != ACTION_APPLY_REMOTE_NATIVE_FILTER)
            selected_action = ACTION_NONE;
    }

    void CreateNewLocalFolder(char *new_folder)
    {
        sprintf(status_message, "%s", "");
        std::string folder = std::string(new_folder);
        folder = Util::Rtrim(Util::Trim(folder, " "), "/");
        std::string path = FS::GetPath(local_directory, folder);
        FS::MkDirs(path);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", folder.c_str());
    }

    void CreateNewRemoteFolder(char *new_folder)
    {
        sprintf(status_message, "%s", "");
        std::string folder = std::string(new_folder);
        folder = Util::Rtrim(Util::Trim(folder, " "), "/");
        std::string path = RemotePool::CurrentClient()->GetPath(remote_directory, folder.c_str());
        if (RemotePool::CurrentClient()->Mkdir(path.c_str()))
        {
            RefreshRemoteFiles(false);
            sprintf(remote_file_to_select, "%s", folder.c_str());
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], RemotePool::CurrentClient()->LastResponse());
        }
    }

    void RenameLocalFolder(const char *old_path, const char *new_path)
    {
        sprintf(status_message, "%s", "");
        std::string new_name = std::string(new_path);
        new_name = Util::Rtrim(Util::Trim(new_name, " "), "/");
        std::string path = FS::GetPath(local_directory, new_name);
        FS::Rename(old_path, path);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", new_name.c_str());
    }

    void RenameRemoteFolder(const char *old_path, const char *new_path)
    {
        sprintf(status_message, "%s", "");
        std::string new_name = std::string(new_path);
        new_name = Util::Rtrim(Util::Trim(new_name, " "), "/");
        std::string path = FS::GetPath(remote_directory, new_name);
        if (RemotePool::CurrentClient()->Rename(old_path, path.c_str()))
        {
            RefreshRemoteFiles(false);
            sprintf(remote_file_to_select, "%s", new_name.c_str());
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], RemotePool::CurrentClient()->LastResponse());
        }
    }

    void *DeleteSelectedLocalFilesThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_DELETE, STR_DELETING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files;
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_local_file);

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            Activities::ItemCurrent(it->path);
            FS::RmRecursive(it->path);
        }
        activity_inprogess = false;
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return nullptr;
    }

    void DeleteSelectedLocalFiles()
    {
        int ret = pthread_create(&bk_activity_thid, NULL, DeleteSelectedLocalFilesThread, NULL);
        if (ret != 0)
        {
            activity_inprogess = false;
            Windows::SetModalMode(false);
            selected_action = ACTION_REFRESH_LOCAL_FILES;
        }
    }

    void *DeleteSelectedRemotesFilesThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_DELETE, STR_DELETING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        if (RemotePool::CurrentClient()->Ping())
        {
            std::vector<DirEntry> files;
            if (multi_selected_remote_files.size() > 0)
                std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(files));
            else
                files.push_back(selected_remote_file);

            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                Activities::ItemCurrent(it->path);
                if (it->isDir)
                    RemotePool::CurrentClient()->Rmdir(it->path, true);
                else
                {
                    sprintf(activity_message, "%s %s", lang_strings[STR_DELETING], it->path.c_str());
                    if (!RemotePool::CurrentClient()->Delete(it->path))
                    {
                        sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], RemotePool::CurrentClient()->LastResponse());
                    }
                }
            }
            selected_action = ACTION_REFRESH_REMOTE_FILES;
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            Disconnect();
        }
        activity_inprogess = false;
        Windows::SetModalMode(false);
        return nullptr;
    }

    void DeleteSelectedRemotesFiles()
    {
        int res = pthread_create(&bk_activity_thid, NULL, DeleteSelectedRemotesFilesThread, NULL);
        if (res != 0)
        {
            activity_inprogess = false;
            Windows::SetModalMode(false);
        }
    }

    static std::string PartialPath(const std::string &path)
    {
        return path + ".part";
    }

    static void SetRetryMessage(int retry, int total_retries)
    {
        char message[256];
        snprintf(message, sizeof(message), "%s (%d/%d)", lang_strings[STR_RETRYING], retry, total_retries);
        snprintf(retry_message, 256, "%s", message);
        Activities::MessageCurrent(message);
    }

    // Retry backoff in 100 ms slices, so a cancel request ends the wait
    // immediately instead of after the full sleep. Returns false when the
    // activity should stop, true when the whole interval elapsed.
    static bool SleepUnlessStopped(uint64_t microseconds)
    {
        while (microseconds > 0)
        {
            if (Activities::Stopped())
                return false;
            uint64_t slice = MIN((uint64_t)100000, microseconds);
            sysUsleep((uint32_t)slice);
            microseconds -= slice;
        }
        return true;
    }

    static void SetResumeMessage(uint64_t downloaded)
    {
        char message[256];
        if (downloaded >= 1024ull * 1024ull * 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f GB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / (1024.0 * 1024.0 * 1024.0));
        else if (downloaded >= 1024ull * 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f MB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / (1024.0 * 1024.0));
        else if (downloaded >= 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f KB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / 1024.0);
        else
            snprintf(message, sizeof(message), "%s (%llu B)", lang_strings[STR_RESUMING_DOWNLOAD], (unsigned long long)downloaded);
        snprintf(retry_message, 256, "%s", message);
        Activities::MessageCurrent(message);
    }

    // True when the job should stop: process shutdown or the user cancelled
    // the job's activity. Worker threads do not own the activity, so the id
    // is captured by the job instead of using the thread-local Stopped().
    static bool ParallelStopped(const ParallelJob *job)
    {
        return Activities::ShutdownRequested() || Activities::IsCancelled(job->activity_id);
    }

    // Downloads into "<dest>.part" and resumes from its current size when a
    // previous attempt was interrupted. The partial file is kept on failure.
    static int DownloadFileResumable(const char *src, const char *dest, uint64_t total_size)
    {
        RemoteClient *client = RemotePool::CurrentClient();
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        std::string state_path = part + ".state";
        int attempts = remote_settings->transfer_retries + 1;

        // A part file left behind by a parallel download holds scattered
        // pieces rather than a contiguous prefix, so its size is not a valid
        // resume offset here. Drop it together with its sidecar and start
        // over.
        if (FS::FileExists(state_path))
        {
            FS::Rm(state_path);
            FS::Rm(part);
        }

        int64_t existing_part = FS::GetSize(part);
        if (existing_part > 0 && (uint64_t)existing_part < total_size)
            SetResumeMessage((uint64_t)existing_part);
        else
        {
            retry_message[0] = '\0';
            Activities::MessageCurrent("");
        }

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (Activities::Stopped())
                return 0;

            int64_t existing = FS::GetSize(part);
            uint64_t offset = existing > 0 ? (uint64_t)existing : 0;
            if (offset > total_size)
            {
                // The remote size changed or an earlier server ignored the
                // range request. Start over rather than keep bad data.
                FS::Rm(part);
                offset = 0;
            }

            if (offset == total_size)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                retry_message[0] = '\0';
                Activities::MessageCurrent("");
                return ret;
            }

            FS::MkDirs(dest_path, true);
            client->Get(part, src, offset);
            int64_t after = FS::GetSize(part);
            if (after == (int64_t)total_size)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                retry_message[0] = '\0';
                Activities::MessageCurrent("");
                return ret;
            }

            if (Activities::Stopped())
                return 0;

            if (attempt + 1 < attempts)
            {
                SetRetryMessage(attempt + 1, remote_settings->transfer_retries);
                SleepUnlessStopped(1000000);
            }
        }

        return 0;
    }

    static void ParallelJobError(ParallelJob *job, const char *fmt, ...)
    {
        pthread_mutex_lock(&parallel_mutex);
        if (job->error[0] == '\0')
        {
            va_list args;
            va_start(args, fmt);
            vsnprintf(job->error, sizeof(job->error), fmt, args);
            va_end(args);
        }
        pthread_mutex_unlock(&parallel_mutex);
    }

    // Stops the pipeline; the workers/writer notice on their next poll.
    static void ParallelStop()
    {
        parallel_abort = true;
    }

    // Feeds the job's activity with the aggregate landed count, so the UI
    // shows one progress bar for the whole file instead of per-worker counts.
    static void ParallelProgressAdd(const ParallelJob *job, uint64_t bytes)
    {
        pthread_mutex_lock(&parallel_mutex);
        parallel_progress += bytes;
        bytes_transfered = (int64_t)parallel_progress;
        pthread_mutex_unlock(&parallel_mutex);

        if (job->activity_id != 0)
            Activities::Progress(job->activity_id, job->total_landed, job->total_size);
        else
            Activities::ProgressCurrent(job->total_landed, job->total_size);
    }

    static char *ParallelTakeBuffer()
    {
        char *buffer = nullptr;
        pthread_mutex_lock(&parallel_queue_mutex);
        if (parallel_buffer_pool_count > 0)
            buffer = parallel_buffer_pool[--parallel_buffer_pool_count];
        pthread_mutex_unlock(&parallel_queue_mutex);
        return buffer;
    }

    static void ParallelReturnBuffer(char *buffer)
    {
        if (buffer == nullptr)
            return;

        bool kept = false;
        pthread_mutex_lock(&parallel_queue_mutex);
        if (parallel_buffer_pool_count < (int)(sizeof(parallel_buffer_pool) / sizeof(parallel_buffer_pool[0])))
        {
            parallel_buffer_pool[parallel_buffer_pool_count++] = buffer;
            kept = true;
        }
        pthread_mutex_unlock(&parallel_queue_mutex);

        if (!kept)
            free(buffer);
    }

    static void ParallelThreadDone()
    {
        parallel_threads_running.fetch_sub(1);
    }

    static void ParallelSetRetryMessage(const ParallelJob *job, int retry, int total_retries)
    {
        char message[256];
        snprintf(message, sizeof(message), "%s (%d/%d)", lang_strings[STR_RETRYING], retry, total_retries);
        pthread_mutex_lock(&parallel_mutex);
        snprintf(retry_message, 256, "%s", message);
        pthread_mutex_unlock(&parallel_mutex);
        if (job->activity_id != 0)
            Activities::Message(job->activity_id, message);
        else
            Activities::MessageCurrent(message);
    }

    // FTP data connections fire the client's transfer callback every
    // callback-bytes block, which would overwrite the aggregated parallel
    // progress with this worker's per-chunk counter. Silence the callback
    // while the worker holds its pooled client and restore it before the
    // client is released back to the pool.
    struct FtpXferCallbackGuard
    {
        FtpClient *client;
        FtpCallbackXfer saved;

        FtpXferCallbackGuard(RemoteClient *remote)
            : client(nullptr), saved(nullptr)
        {
            if (remote != nullptr && remote->clientType() == CLIENT_TYPE_FTP)
            {
                client = (FtpClient *)remote;
                saved = client->GetCallbackXferFunction();
                client->SetCallbackXferFunction(nullptr);
            }
        }

        ~FtpXferCallbackGuard()
        {
            if (client != nullptr)
                client->SetCallbackXferFunction(saved);
        }
    };

    // Coordinator: extends the part file so that target is inside it. It only
    // ever grows the file (never shrinks it) and is serialized with the
    // writer's piece writes under the same lock, so parallel_allocated always
    // equals the true file size and a late extension can never cut off bytes
    // another thread already wrote.
    //
    // Preferred extension is ftruncate() on the part file's descriptor. If it
    // is rejected the file is grown by writing zeros at the end, the same
    // mechanism the resumable single-stream download relies on. The mode that
    // worked is remembered, so later extensions skip the failed attempt.
    static bool ParallelEnsureAllocated(ParallelJob *job, uint64_t target)
    {
        pthread_mutex_lock(&parallel_alloc_mutex);
        if (target <= parallel_allocated)
        {
            pthread_mutex_unlock(&parallel_alloc_mutex);
            return true;
        }

        if (parallel_extend_mode != 3)
        {
            bool extended = false;
            if (parallel_extend_mode == 0 || parallel_extend_mode == 1)
            {
                if (ftruncate(job->fd, (off_t)target) == 0)
                {
                    parallel_extend_mode = 1;
                    extended = true;
                }
            }
            if (extended)
            {
                parallel_allocated = target;
                pthread_mutex_unlock(&parallel_alloc_mutex);
                return true;
            }
            if (parallel_extend_mode == 0)
                parallel_extend_mode = 3; // ftruncate rejected: zero-fill
        }

        // Zero-fill fallback: seek to the current end and write zeros in
        // blocks. The explicit zeros also leave no garbage behind in regions
        // whose pieces have not landed yet.
        uint8_t zeros[256 * 1024];
        memset(zeros, 0, sizeof(zeros));

        uint64_t pos = parallel_allocated;
        bool ok = true;
        while (pos < target && ok)
        {
            uint64_t n = MIN((uint64_t)sizeof(zeros), target - pos);
            if (FS::Seek(job->fd, pos) < 0)
                ok = false;
            else
            {
                int wrote = FS::Write(job->fd, zeros, (uint32_t)n);
                ok = (wrote >= 0 && (uint64_t)wrote == n);
            }
            pos += n;
        }

        if (!ok)
        {
            // Resync to the real size before reporting the failure.
            int64_t on_disk = FS::GetSize(job->part_path);
            if (on_disk > 0)
                parallel_allocated = (uint64_t)on_disk;
            pthread_mutex_unlock(&parallel_alloc_mutex);
            return false;
        }

        parallel_allocated = target;
        pthread_mutex_unlock(&parallel_alloc_mutex);
        return true;
    }

    // Publishes one piece to the FIFO write queue, blocking while the queue
    // is at capacity so download memory stays bounded. Pieces do not have to
    // be published in order: the writer lands each piece at its absolute
    // offset. On success this TAKES OWNERSHIP of `data` (the queue frees it
    // once the writer lands the piece); on failure the caller keeps it.
    // Returns false when the piece was not queued (job stopping, or OOM);
    // the caller then stops the transfer.
    static bool ParallelPublish(ParallelJob *job, uint64_t part, uint64_t offset,
                                char *data, uint64_t size)
    {
        ParallelPendingChunk *node = (ParallelPendingChunk *)malloc(sizeof(ParallelPendingChunk));
        if (node == nullptr)
        {
            ParallelJobError(job, "worker out of memory (queue piece)");
            ParallelStop();
            return false;
        }

        pthread_mutex_lock(&parallel_queue_mutex);
        // Poll with a short sleep instead of a condition variable: pte's
        // condvar uses a single wakeup token (baton) scheme that loses
        // wakeups when several threads wait on the cond.
        while (parallel_queue_count >= parallel_queue_cap && !parallel_abort && !ParallelStopped(job))
        {
            pthread_mutex_unlock(&parallel_queue_mutex);
            sysUsleep(1000);
            pthread_mutex_lock(&parallel_queue_mutex);
        }

        if (parallel_abort || ParallelStopped(job))
        {
            // Job stopping: drop the node; caller still owns `data`.
            pthread_mutex_unlock(&parallel_queue_mutex);
            free(node);
            return false;
        }

        node->part = part;
        node->offset = offset;
        node->size = size;
        node->data = data; // take ownership of the caller's buffer
        node->next = nullptr;
        if (parallel_queue_tail != nullptr)
            parallel_queue_tail->next = node;
        else
            parallel_queue_head = node;
        parallel_queue_tail = node;
        parallel_queue_count++;
        pthread_mutex_unlock(&parallel_queue_mutex);
        return true;
    }

    // Range callback: stages received bytes and publishes each finished
    // PARALLEL_DOWNLOAD_CHUNK_SIZE piece. Blocking here while the queue is
    // full is the backpressure - the client waits for the write callback,
    // which throttles the connection instead of buffering in memory.
    static int ParallelStreamData(void *ctxp, const void *data, uint64_t len)
    {
        ParallelStreamCtx *ctx = (ParallelStreamCtx *)ctxp;
        const char *src = (const char *)data;
        uint64_t remaining = len;

        if (parallel_abort || ParallelStopped(ctx->job))
        {
            ctx->aborted = true;
            return 0;
        }

        // Staging is allocated lazily and re-allocated after every published
        // piece, because ParallelPublish takes ownership of it. Buffers come
        // from the reuse pool first: newlib's free can trim the heap, so a
        // buffer churned per piece makes every piece call the kernel memory
        // mapper (sbrk) while the allocator lock is held, which stalls the
        // UI thread's per-frame allocations.
        if (ctx->staging == nullptr)
        {
            ctx->staging = ParallelTakeBuffer();
            if (ctx->staging == nullptr)
                ctx->staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
            if (ctx->staging == nullptr)
            {
                ParallelJobError(ctx->job, "worker %d out of memory (staging)", ctx->part);
                ParallelStop();
                ctx->aborted = true;
                return 0;
            }
        }

        while (remaining > 0)
        {
            uint64_t take = MIN(PARALLEL_DOWNLOAD_CHUNK_SIZE - ctx->staging_fill, remaining);
            memcpy(ctx->staging + ctx->staging_fill, src, (size_t)take);
            ctx->staging_fill += take;
            src += take;
            remaining -= take;

            if (ctx->staging_fill == PARALLEL_DOWNLOAD_CHUNK_SIZE)
            {
                char *full = ctx->staging;
                ctx->staging = nullptr; // ownership moves on success
                if (!ParallelPublish(ctx->job, (uint64_t)ctx->part, ctx->start + ctx->published,
                                     full, PARALLEL_DOWNLOAD_CHUNK_SIZE))
                {
                    ctx->staging = full; // not queued: we still own it
                    ctx->aborted = true;
                    return 0;
                }
                ctx->published += PARALLEL_DOWNLOAD_CHUNK_SIZE;
                ctx->staging_fill = 0;
                ctx->staging = ParallelTakeBuffer();
                if (ctx->staging == nullptr)
                    ctx->staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
                if (ctx->staging == nullptr)
                {
                    ParallelJobError(ctx->job, "worker %d out of memory (staging)", ctx->part);
                    ParallelStop();
                    ctx->aborted = true;
                    return 0;
                }
            }
        }

        return (int)len;
    }

    // Worker body: streams one partition through its range request and
    // publishes the pieces. Runs under ParallelPartThread, which accounts for
    // the worker slot on the way out.
    static void ParallelPartRun(ParallelPartArg *arg)
    {
        ParallelJob *job = arg->job;

        // Nothing to do for a partition beyond the file size, or one the
        // state sidecar already fully landed.
        if (arg->resume_at >= arg->end)
            return;

        // Staggered pre-allocation: extend the part file up to this
        // partition's start offset before any connection is opened, so the
        // range request never idles while the disk zero-fills. The
        // coordinator only grows the file, so extensions running out of
        // order are harmless.
        if (!ParallelEnsureAllocated(job, arg->start))
        {
            ParallelJobError(job, "part %d: cannot pre-allocate to %llu: %s",
                             arg->index, (unsigned long long)arg->start, strerror(errno));
            ParallelStop();
            return;
        }

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            // This partition cannot be downloaded; the job ends incomplete
            // and the part file stays behind for the next resume.
            ParallelJobError(job, "no connection available for worker %d", arg->index);
            return;
        }

        RemoteClient *client = RemotePool::CurrentClient();

        // Declared after thread_client so the callback is restored before the
        // pooled client is released back to the pool.
        FtpXferCallbackGuard xfercb_guard(client);

        // Staging is owned by the stream context and allocated lazily inside
        // ParallelStreamData, because ParallelPublish takes ownership of each
        // full piece. Nothing to pre-allocate or free here.

        const int attempts = remote_settings->transfer_retries + 1;
        uint64_t next_offset = arg->resume_at;
        bool streamed = false;

        for (int attempt = 0; attempt < attempts && !streamed; attempt++)
        {
            if (ParallelStopped(job) || parallel_abort)
                break;

            ParallelStreamCtx ctx;
            ctx.job = job;
            ctx.part = arg->index;
            ctx.start = next_offset;
            ctx.published = 0;
            ctx.staging = nullptr;
            ctx.staging_fill = 0;
            ctx.aborted = false;

            if (client->GetRangeStream(job->src, &ctx, next_offset, arg->end - next_offset,
                                       ParallelStreamData) == 1)
            {
                // Publish the tail piece; it is partial only at the file end.
                if (ctx.staging_fill == 0)
                {
                    ParallelReturnBuffer(ctx.staging); // drop any empty buffer
                    ctx.staging = nullptr;
                    streamed = true;
                }
                else
                {
                    char *tail = ctx.staging;
                    ctx.staging = nullptr;
                    if (ParallelPublish(job, (uint64_t)arg->index, ctx.start + ctx.published,
                                        tail, ctx.staging_fill))
                        streamed = true; // queue owns `tail`
                    else
                        ParallelReturnBuffer(tail); // not queued: return it here
                }
                break;
            }

            if (ctx.aborted || ParallelStopped(job) || parallel_abort)
            {
                ParallelReturnBuffer(ctx.staging); // worker still owns the partial buffer
                break;                             // cancelled or aborted, not a transfer failure
            }

            ParallelJobError(job, "part %d at %llu: %s",
                             arg->index, (unsigned long long)next_offset, client->LastResponse());
            if (attempt + 1 < attempts)
            {
                ParallelSetRetryMessage(job, attempt + 1, remote_settings->transfer_retries);
                // Cancel-aware backoff: the job's stop flag ends the wait
                // early instead of sleeping the full second.
                for (int slice = 0; slice < 10; slice++)
                {
                    if (ParallelStopped(job) || parallel_abort)
                        break;
                    sysUsleep(100000);
                }
            }

            // Resume after the last piece that reached the queue; the writer
            // still lands those pieces, so the retry only covers the gap.
            next_offset = ctx.start + ctx.published;
            ParallelReturnBuffer(ctx.staging); // drop the unpublished partial buffer before retry
        }
    }

    static void *ParallelPartThread(void *argp)
    {
        ParallelPartRun((ParallelPartArg *)argp);

        // Account for this worker before the writer's next poll: once the
        // queue is empty and no worker is left, the job cannot finish any
        // further.
        parallel_workers_remaining.fetch_sub(1);

        ParallelThreadDone();
        return nullptr;
    }

    // Consumer: lands pieces as they arrive, in any order. Each piece is
    // written at its absolute offset under the allocation coordinator lock,
    // which keeps the allocated size in step with the writes so a staggered
    // pre-allocation can never shrink the file underneath landed data.
    static void *ParallelWriterThreadBody(void *argp)
    {
        ParallelJob *job = (ParallelJob *)argp;
        ParallelState state;
        state.magic = PARALLEL_STATE_MAGIC;
        state.version = PARALLEL_STATE_VERSION;
        state.num_parts = (uint32_t)job->num_parts;
        state.reserved = 0;
        state.total_size = job->total_size;

        while (!ParallelStopped(job) && !parallel_abort)
        {
            ParallelPendingChunk *node = nullptr;
            {
                pthread_mutex_lock(&parallel_queue_mutex);
                // Poll with a short sleep instead of a condition variable:
                // pte's condvar uses a single wakeup token (baton) scheme
                // that loses wakeups when several threads wait on the cond.
                while (!parallel_abort && !ParallelStopped(job) &&
                       job->total_landed < job->total_size &&
                       parallel_queue_head == nullptr &&
                       parallel_workers_remaining.load() > 0)
                {
                    pthread_mutex_unlock(&parallel_queue_mutex);
                    sysUsleep(1000);
                    pthread_mutex_lock(&parallel_queue_mutex);
                }

                if (parallel_abort || ParallelStopped(job) || job->total_landed >= job->total_size)
                {
                    pthread_mutex_unlock(&parallel_queue_mutex);
                    break;
                }
                if (parallel_queue_head == nullptr)
                {
                    pthread_mutex_unlock(&parallel_queue_mutex);
                    break; // no worker left and nothing queued: job stays incomplete
                }

                // Plain FIFO: pieces may land out of order; each write is
                // self-contained at its own offset.
                node = parallel_queue_head;
                parallel_queue_head = node->next;
                if (parallel_queue_head == nullptr)
                    parallel_queue_tail = nullptr;
                parallel_queue_count--;
                pthread_mutex_unlock(&parallel_queue_mutex);
            }

            uint64_t offset = node->offset;
            uint64_t size = node->size;

            // Land the piece at its absolute offset. FS::Seek/FS::Write are
            // raw descriptor operations, which bypass newlib's stdio buffer
            // layer - much slower on this filesystem.
            bool wrote = false;
            {
                pthread_mutex_lock(&parallel_alloc_mutex);
                wrote = (FS::Seek(job->fd, offset) >= 0) &&
                        ((uint64_t)FS::Write(job->fd, node->data, (uint32_t)size) == size);
                if (wrote && offset + size > parallel_allocated)
                    parallel_allocated = offset + size;
                pthread_mutex_unlock(&parallel_alloc_mutex);
            }

            if (!wrote)
            {
                ParallelJobError(job, "piece at %llu: write failed: %s",
                                 (unsigned long long)offset, strerror(errno));
                ParallelReturnBuffer(node->data);
                free(node);
                ParallelStop();
                break;
            }

            // Within a partition pieces arrive in stream order and the queue
            // is FIFO, so the landed count is always a contiguous prefix.
            job->landed[node->part] = offset + size - node->part * job->part_size;
            job->total_landed += size;

            ParallelProgressAdd(job, size);

            if (job->state_file >= 0)
            {
                // Rewrite the whole sidecar; a torn write would only cost a
                // resume, never data.
                memcpy(state.landed, job->landed, sizeof(state.landed));
                FS::Seek(job->state_file, 0);
                FS::Write(job->state_file, &state, sizeof(state));
            }

            ParallelReturnBuffer(node->data);
            free(node);
        }

        // Drop anything still queued so no piece buffer leaks (abort/stop
        // paths; on a clean finish the queue is already empty).
        {
            pthread_mutex_lock(&parallel_queue_mutex);
            ParallelPendingChunk *node = parallel_queue_head;
            while (node != nullptr)
            {
                ParallelPendingChunk *next = node->next;
                // The queue mutex is already held here, so free directly
                // instead of going through the pool helper.
                free(node->data);
                free(node);
                node = next;
            }
            parallel_queue_head = nullptr;
            parallel_queue_tail = nullptr;
            parallel_queue_count = 0;
            pthread_mutex_unlock(&parallel_queue_mutex);
        }

        return nullptr;
    }

    static void *ParallelWriterThread(void *argp)
    {
        void *ret = ParallelWriterThreadBody(argp);
        ParallelThreadDone();
        return ret;
    }

    static int DownloadFileParallel(const char *src, const char *dest, uint64_t total_size)
    {
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        std::string state = part + ".state";
        parallel_error[0] = '\0';

        int num_threads = remote_settings->parallel_download_threads;
        if (num_threads < 1)
            num_threads = 1;
        if (num_threads > MAX_PARALLEL_DOWNLOAD_THREADS)
            num_threads = MAX_PARALLEL_DOWNLOAD_THREADS;

        const uint64_t part_size = (total_size + (uint64_t)num_threads - 1) / (uint64_t)num_threads;

        FS::MkDirs(dest_path, true);

        // Read the resume sidecar. It is only trusted when it matches the
        // current layout (magic, version, partition count, file size) and
        // the part file still holds every landed byte.
        ParallelState st;
        memset(&st, 0, sizeof(st));
        bool resume = false;
        bool sidecar_present = FS::FileExists(state);
        uint64_t state_sum = 0;

        if (sidecar_present && FS::GetSize(state) == (int64_t)sizeof(ParallelState))
        {
            int f = FS::OpenRead(state);
            if (f >= 0)
            {
                if (FS::Read(f, &st, sizeof(st)) == (int)sizeof(st) &&
                    st.magic == PARALLEL_STATE_MAGIC &&
                    st.version == PARALLEL_STATE_VERSION &&
                    st.num_parts == (uint32_t)num_threads &&
                    st.total_size == total_size)
                {
                    bool valid = true;
                    uint64_t max_end = 0;
                    for (int i = 0; i < num_threads; i++)
                    {
                        uint64_t pstart = (uint64_t)i * part_size;
                        uint64_t pend = MIN(pstart + part_size, total_size);
                        uint64_t psize = pend > pstart ? pend - pstart : 0;
                        if (st.landed[i] > psize)
                        {
                            valid = false;
                            break;
                        }
                        state_sum += st.landed[i];
                        if (pstart + st.landed[i] > max_end)
                            max_end = pstart + st.landed[i];
                    }

                    int64_t part_size_on_disk = FS::GetSize(part);
                    if (valid && state_sum == total_size && part_size_on_disk == (int64_t)total_size)
                    {
                        // Every piece landed before the previous run renamed
                        // it: finish the job.
                        FS::Close(f);
                        int ret = FS::Move(part, dest_path) ? 1 : 0;
                        if (ret)
                            FS::Rm(state);
                        retry_message[0] = '\0';
                        Activities::MessageCurrent("");
                        return ret;
                    }

                    resume = valid && state_sum < total_size && part_size_on_disk >= (int64_t)max_end;
                }
                FS::Close(f);
            }
        }

        int part_fd = -1;
        if (resume)
        {
            part_fd = FS::OpenUpdate(part);
            if (part_fd < 0)
            {
                // A leftover file that cannot even be opened is discarded and
                // the download starts over.
                FS::Rm(state);
                FS::Rm(part);
                resume = false;
            }
        }

        if (!resume)
        {
            // Without a usable sidecar, a leftover part file is a contiguous
            // prefix from a single-stream resumable run (a parallel run always
            // leaves a sidecar behind). Derive this run's partition progress
            // from it: partitions the prefix already covers need no download
            // and the rest resume from the prefix end.
            int64_t on_disk = FS::GetSize(part);
            uint64_t prefix = on_disk > 0 ? (uint64_t)on_disk : 0;

            if (sidecar_present)
            {
                // Leftover of a parallel run whose layout this run cannot
                // reuse (different thread count, changed remote size, or a
                // torn sidecar). Its pieces landed out of order, so the part
                // file is not a contiguous prefix: discard both and start
                // over.
                FS::Rm(state);
                FS::Rm(part);
                prefix = 0;
            }
            else if (prefix > 0 && prefix == total_size)
            {
                // A finished single-stream download whose rename never ran.
                retry_message[0] = '\0';
                Activities::MessageCurrent("");
                return FS::Move(part, dest_path) ? 1 : 0;
            }
            else if (prefix > total_size)
            {
                // Stale prefix from a larger earlier version of the file:
                // discard it, matching the single-stream resume path.
                FS::Rm(part);
                prefix = 0;
            }

            memset(&st, 0, sizeof(st));
            st.magic = PARALLEL_STATE_MAGIC;
            st.version = PARALLEL_STATE_VERSION;
            st.num_parts = (uint32_t)num_threads;
            st.total_size = total_size;

            state_sum = 0;
            if (prefix > 0)
            {
                for (int i = 0; i < num_threads; i++)
                {
                    uint64_t pstart = (uint64_t)i * part_size;
                    uint64_t pend = MIN(pstart + part_size, total_size);
                    uint64_t covered = prefix >= pend ? pend - pstart
                                                      : (prefix > pstart ? prefix - pstart : 0);
                    st.landed[i] = covered;
                    state_sum += covered;
                }
                part_fd = FS::OpenUpdate(part);
            }
            else
            {
                part_fd = FS::Create(part);
            }

            if (part_fd < 0)
            {
                // The part file cannot be reused or created. Fall back to the
                // single-stream resumable download.
                FS::Rm(state);
                FS::Rm(part);
                return DownloadFileResumable(src, dest, total_size);
            }

            // The sidecar is mandatory: every parallel run must leave one
            // behind, otherwise a later run cannot tell scattered pieces from
            // a contiguous prefix.
            int f = FS::Create(state);
            if (f < 0)
            {
                FS::Close(part_fd);
                FS::Rm(part);
                return DownloadFileResumable(src, dest, total_size);
            }
            FS::Write(f, &st, sizeof(st));
            FS::Close(f);
        }

        if (part_fd < 0)
        {
            snprintf(parallel_error, sizeof(parallel_error), "cannot open part file: %s", strerror(errno));
            return 0;
        }

        int state_file = FS::OpenUpdate(state);

        // The sidecar (or the converted single-stream prefix) accounts for
        // the bytes already on disk.
        uint64_t already = state_sum;

        if (already > 0)
            SetResumeMessage(already);
        else
        {
            retry_message[0] = '\0';
            Activities::MessageCurrent("");
        }

        {
            int64_t on_disk = FS::GetSize(part);
            pthread_mutex_lock(&parallel_alloc_mutex);
            parallel_allocated = on_disk > 0 ? (uint64_t)on_disk : 0;
            pthread_mutex_unlock(&parallel_alloc_mutex);
        }

        pthread_mutex_lock(&parallel_mutex);
        parallel_progress = already;
        bytes_transfered = (int64_t)already;
        pthread_mutex_unlock(&parallel_mutex);

        parallel_abort = false;
        parallel_workers_remaining.store(num_threads);

        pthread_mutex_lock(&parallel_queue_mutex);
        parallel_queue_head = nullptr;
        parallel_queue_tail = nullptr;
        parallel_queue_count = 0;
        parallel_queue_cap = PARALLEL_DOWNLOAD_QUEUE_CHUNKS;
        pthread_mutex_unlock(&parallel_queue_mutex);

        ParallelJob job;
        job.src = src;
        job.part_path = part;
        job.total_size = total_size;
        job.num_parts = (uint64_t)num_threads;
        job.part_size = part_size;
        job.total_landed = already;
        memcpy(job.landed, st.landed, sizeof(job.landed));
        job.error[0] = '\0';
        job.activity_id = Activities::CurrentId();
        job.fd = part_fd;
        job.state_file = state_file;

        // Threads are detached; completion is tracked with
        // parallel_threads_running so their resources are released when they
        // exit instead of requiring a join.
        pthread_attr_t thread_attr;
        pthread_attr_init(&thread_attr);
        pthread_attr_setdetachstate(&thread_attr, PTHREAD_CREATE_DETACHED);

        // One writer lands pieces as they arrive, in any order; one worker
        // per partition streams its range and publishes the pieces. A worker
        // that fails to start only costs its own partition: the job ends
        // incomplete and the next run resumes it.
        pthread_t writer_thread;
        bool writer_ok = false;
        parallel_threads_running.fetch_add(1);
        if (pthread_create(&writer_thread, &thread_attr, ParallelWriterThread, &job) == 0)
            writer_ok = true;
        else
            parallel_threads_running.fetch_sub(1);

        if (!writer_ok)
        {
            // Without the writer nothing can be landed. Fall back to the
            // single-stream resumable download. The part file must go too:
            // pieces land out of order, so it is not a valid prefix for the
            // single-stream resume path.
            close(part_fd);
            if (state_file >= 0)
                FS::Close(state_file);
            FS::Rm(state);
            FS::Rm(part);
            pthread_attr_destroy(&thread_attr);
            return DownloadFileResumable(src, dest, total_size);
        }

        ParallelPartArg args[MAX_PARALLEL_DOWNLOAD_THREADS];
        int num_workers = 0;
        for (int i = 0; i < num_threads; i++)
        {
            args[i].job = &job;
            args[i].index = i;
            args[i].start = (uint64_t)i * part_size;
            args[i].end = MIN(args[i].start + part_size, total_size);
            args[i].resume_at = args[i].start + job.landed[i];

            // Claim the thread slot before the thread can run, so a worker
            // that fails to start is still accounted for.
            parallel_threads_running.fetch_add(1);
            pthread_t worker_thread;
            if (pthread_create(&worker_thread, &thread_attr, ParallelPartThread, &args[i]) != 0)
            {
                parallel_threads_running.fetch_sub(1);
                ParallelJobError(&job, "failed to start worker %d", i);
                parallel_workers_remaining.fetch_sub(1);
                continue;
            }
            num_workers++;
        }
        pthread_attr_destroy(&thread_attr);

        // Workers stop once their partition is streamed or the job aborts;
        // the writer stops once every piece has landed, the job aborts, or no
        // worker is left to feed it. pte's pthread_join busy-polls with
        // sysThreadYield(), so poll the completion counter with a short
        // sleep instead.
        while (parallel_threads_running.load() > 0)
            sysUsleep(1000);

        close(part_fd);
        if (state_file >= 0)
            FS::Close(state_file);

        // Release the piece buffers that were kept for reuse by this job.
        for (int i = 0; i < parallel_buffer_pool_count; i++)
            free(parallel_buffer_pool[i]);
        parallel_buffer_pool_count = 0;

        bool all_done = (job.total_landed == total_size) && !ParallelStopped(&job);

        if (all_done)
        {
            int ret = FS::Move(part, dest_path) ? 1 : 0;
            if (ret)
                FS::Rm(state);
            retry_message[0] = '\0';
            Activities::MessageCurrent("");
            return ret;
        }

        // Keep the part file and state file so the next run can resume from
        // the first missing piece of each partition.
        if (job.error[0] != '\0')
            snprintf(parallel_error, sizeof(parallel_error), "%s", job.error);
        return 0;
    }

    // Uploads through "<dest>.part" and resumes from the remote temporary
    // file's current size when the client supports offset writes. The partial
    // remote file is kept on failure.
    static int UploadFileResumable(const char *src, const char *dest, uint64_t total_size)
    {
        RemoteClient *client = RemotePool::CurrentClient();
        std::string part = PartialPath(dest);
        int attempts = remote_settings->transfer_retries + 1;
        retry_message[0] = '\0';
        Activities::MessageCurrent("");

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (Activities::Stopped())
                return 0;

            int64_t remote_size = -1;
            uint64_t offset = (client->Size(part, &remote_size) && remote_size >= 0) ? (uint64_t)remote_size : 0;
            if (offset > total_size)
            {
                client->Delete(part);
                offset = 0;
            }

            if (offset < total_size)
            {
                prev_tick = Util::GetTick();
                sprintf(activity_message, "%s %s\n", lang_strings[STR_UPLOADING], src);
                int ret = client->Put(src, part, offset);
                if (ret < 0)
                {
                    // The client rejected resuming (e.g. WebDAV PATCH is not
                    // supported). Do not retry the same unsupported operation.
                    retry_message[0] = '\0';
                    Activities::MessageCurrent("");
                    return 0;
                }

                int64_t after = -1;
                bool after_ok = client->Size(part, &after) && after >= 0;
                if ((after_ok && (uint64_t)after == total_size) || (ret && !after_ok))
                    offset = total_size;
            }

            if (offset == total_size)
            {
                if (client->Rename(part, dest))
                {
                    retry_message[0] = '\0';
                    Activities::MessageCurrent("");
                    return 1;
                }
                // Some servers refuse to replace an existing destination.
                // Only remove it when the rename actually needs that.
                if (client->FileExists(dest))
                {
                    client->Delete(dest);
                    if (client->Rename(part, dest))
                    {
                        retry_message[0] = '\0';
                        Activities::MessageCurrent("");
                        return 1;
                    }
                }
            }

            if (Activities::Stopped())
                return 0;

            if (attempt + 1 < attempts)
            {
                SetRetryMessage(attempt + 1, remote_settings->transfer_retries);
                SleepUnlessStopped(1000000);
            }
        }

        return 0;
    }

    // Only one overwrite question is shown at a time; the answer belongs to the
    // operation that asked it. The per-thread overwrite policy snapshot now
    // lives in the activity tracker (Activities::OverwriteType), taken by
    // Activities::Guard when the worker thread registers its activity.
    static pthread_mutex_t confirm_mutex = PTHREAD_MUTEX_INITIALIZER;

    // Asks the user whether dest may be overwritten and returns true when it may.
    static bool PromptOverwrite(const char *dest)
    {
        pthread_mutex_lock(&confirm_mutex);
        sprintf(confirm_message, "%s %s?", lang_strings[STR_OVERWRITE], dest);
        confirm_kind = CONFIRM_KIND_OVERWRITE;
        confirm_state = CONFIRM_WAIT;
        action_to_take = selected_action;
        activity_inprogess = false;
        while (confirm_state == CONFIRM_WAIT)
        {
            sysUsleep(100000);
        }
        activity_inprogess = true;
        selected_action = action_to_take;
        if (confirm_state == CONFIRM_ALL)
        {
            dont_prompt_overwrite = true;
            Activities::SetOverwriteType(OVERWRITE_ALL);
            confirm_state = CONFIRM_YES;
        }
        else if (confirm_state == CONFIRM_CANCEL)
        {
            // Cancel stops the whole transfer: skip this file and abort
            // every remaining file in the current operation.
            stop_activity = true;
            Activities::Cancel(Activities::CurrentId());
            confirm_state = CONFIRM_NO;
        }
        pthread_mutex_unlock(&confirm_mutex);
        return confirm_state == CONFIRM_YES;
    }

    int UploadFile(const char *src, const char *dest)
    {
        int ret;
        retry_message[0] = '\0';
        Activities::MessageCurrent("");
        if (!RemotePool::CurrentClient()->Ping())
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return 0;
        }

        if (Activities::OverwriteType() == OVERWRITE_PROMPT && RemotePool::CurrentClient()->FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && RemotePool::CurrentClient()->FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (confirm_state == CONFIRM_YES)
        {
            prev_tick = Util::GetTick();

            int64_t local_size = FS::GetSize(src);
            if (local_size > (int64_t)remote_settings->resume_file_size && RemotePool::CurrentClient()->SupportsResumeUpload(dest))
                return UploadFileResumable(src, dest, (uint64_t)local_size);

            return RemotePool::CurrentClient()->Put(src, dest);
        }

        return 1;
    }

    int Upload(const DirEntry &src, const char *dest)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = FS::ListDir(src.path, &err);
            RemotePool::CurrentClient()->Mkdir(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + entries[i].name.size() + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name.c_str());

                if (entries[i].isDir)
                {
                    if (entries[i].name == "..")
                        continue;

                    RemotePool::CurrentClient()->Mkdir(new_path);
                    ret = Upload(entries[i], new_path);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    Activities::ItemCurrent(entries[i].path);
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_UPLOADING], entries[i].path.c_str());
                    bytes_to_download = entries[i].file_size;
                    bytes_transfered = 0;
                    prev_tick = Util::GetTick();
                    ret = UploadFile(entries[i].path.c_str(), new_path);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_UPLOAD_MSG], entries[i].path.c_str());
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + src.name.size() + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name.c_str());
            Activities::ItemCurrent(src.path);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_UPLOADING], src.name.c_str());
            bytes_to_download = src.file_size;
            ret = UploadFile(src.path.c_str(), new_path);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_UPLOAD_MSG], src.name.c_str());
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *UploadFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_UPLOAD, STR_UPLOADING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        file_transfering = true;

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (it->isDir)
            {
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name.c_str());
                Upload(*it, new_dir);
            }
            else
            {
                Upload(*it, target.c_str());
            }
        }
        activity_inprogess = false;
        file_transfering = false;
        multi_selected_local_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return nullptr;
    }

    void UploadFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_local_file);
        job->target = remote_directory;

        int res = pthread_create(&bk_activity_thid, NULL, UploadFilesThread, job);
        if (res != 0)
        {
            delete job;
            activity_inprogess = false;
            file_transfering = false;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
            selected_action = ACTION_REFRESH_REMOTE_FILES;
        }
    }

    int DownloadFile(const char *src, const char *dest)
    {
        bytes_transfered = 0;
        prev_tick = Util::GetTick();
        parallel_error[0] = '\0';
        if (!RemotePool::CurrentClient()->Size(src, &bytes_to_download))
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return 0;
        }

        if (Activities::OverwriteType() == OVERWRITE_PROMPT && FS::FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && FS::FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (confirm_state == CONFIRM_YES)
        {
            prev_tick = Util::GetTick();

            if (bytes_to_download > (int64_t)remote_settings->resume_file_size && bytes_to_download > 0 && RemotePool::CurrentClient()->SupportsRange(src))
            {
                if (remote_settings->parallel_download_threads > 1)
                    return DownloadFileParallel(src, dest, (uint64_t)bytes_to_download);
                return DownloadFileResumable(src, dest, (uint64_t)bytes_to_download);
            }

            return RemotePool::CurrentClient()->Get(dest, src);
        }

        return 1;
    }

    int Download(const DirEntry &src, const char *dest)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = RemotePool::CurrentClient()->ListDir(src.path);
            FS::MkDirs(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + entries[i].name.size() + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name.c_str());

                if (entries[i].isDir)
                {
                    if (entries[i].name == "..")
                        continue;

                    FS::MkDirs(new_path);
                    ret = Download(entries[i], new_path);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    Activities::ItemCurrent(entries[i].path);
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DOWNLOADING], entries[i].path.c_str());
                    ret = DownloadFile(entries[i].path.c_str(), new_path);
                    if (ret <= 0)
                    {
                        if (parallel_error[0] != '\0')
                            snprintf(status_message, 1023, "%s %s - %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], entries[i].path.c_str(), parallel_error);
                        else
                            sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], entries[i].path.c_str());
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + src.name.size() + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name.c_str());
            Activities::ItemCurrent(src.path);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DOWNLOADING], src.path.c_str());
            ret = DownloadFile(src.path.c_str(), new_path);
            if (ret <= 0)
            {
                free(new_path);
                if (parallel_error[0] != '\0')
                    snprintf(status_message, 1023, "%s %s - %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], src.path.c_str(), parallel_error);
                else
                    sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], src.path.c_str());
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *DownloadFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_DOWNLOAD, STR_DOWNLOADING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        file_transfering = true;

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            Activities::ItemCurrent(it->path);
            if (it->isDir)
            {
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name.c_str());
                Download(*it, new_dir);
            }
            else
            {
                Download(*it, target.c_str());
            }
        }
        file_transfering = false;
        activity_inprogess = false;
        multi_selected_remote_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return nullptr;
    }

    void DownloadFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        if (multi_selected_remote_files.size() > 0)
            std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_remote_file);
        job->target = local_directory;

        int res = pthread_create(&bk_activity_thid, NULL, DownloadFilesThread, job);
        if (res != 0)
        {
            delete job;
            file_transfering = false;
            activity_inprogess = false;
            multi_selected_remote_files.clear();
            Windows::SetModalMode(false);
            selected_action = ACTION_REFRESH_LOCAL_FILES;
        }
    }

    int DownloadAndInstallPkg(const std::string &filename, PKGHeader *header)
    {
        char local_file[2000];
        sprintf(local_file, "%s/%s.pkg", temp_folder, header->content_id);

        sprintf(activity_message, "%s %s to %s", lang_strings[STR_DOWNLOADING], filename.c_str(), local_file);
        RemotePool::CurrentClient()->Size(filename, &bytes_to_download);
        bytes_transfered = 0;
        prev_tick = Util::GetTick();
        file_transfering = true;
        int ret = RemotePool::CurrentClient()->Get(local_file, filename);
        if (ret == 0)
            return 0;

        std::string pkg_folder = filename.substr(0, filename.find_last_of("/"));
        INSTALLER::DownloadRapOrRif(pkg_folder, header);
        
        return INSTALLER::InstallLocalPkg(local_file, header);
    }

    // Client-parameterized twin for the web server (the native version above
    // reads RemotePool::CurrentClient() and drives the activity globals).
    int InstallPkgByDownload(RemoteClient *client, const std::string &path, PKGHeader *header)
    {
        if (client == nullptr)
            return 0;

        char local_file[2000];
        snprintf(local_file, sizeof(local_file), "%s/%llu.pkg", temp_folder,
                 (unsigned long long)Util::GetTick());

        if (client->Get(local_file, path) == 0)
        {
            FS::Rm(local_file);
            return 0;
        }

        // rap/rif live next to the package on the remote site.
        std::string pkg_folder = path.substr(0, path.find_last_of("/"));
        INSTALLER::DownloadRapOrRif(client, pkg_folder, header);

        int ret = INSTALLER::InstallLocalPkg(local_file, header);
        if (ret == 0)
            FS::Rm(local_file);
        return ret;
    }

    void *InstallRemotePkgsThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        int failed = 0;
        int success = 0;
        int skipped = 0;
        // Declared up here: the confirm path below uses goto, which cannot
        // jump over this initialization.
        uint32_t index = 0;

        std::vector<DirEntry> files;
        if (multi_selected_remote_files.size() > 0)
            std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_remote_file);

        bool download_and_install = false;
        if (remote_settings->enable_bd)
        {
            std::string url = INSTALLER::getRemoteUrl(files.begin()->path);
            sprintf(activity_message, "%s", lang_strings[STR_CHECKING_REMOTE_SERVER_MSG]);
            Activities::MessageCurrent(lang_strings[STR_CHECKING_REMOTE_SERVER_MSG]);
            file_transfering = false;
            if (!INSTALLER::canInstallRemotePkg(url))
            {
                confirm_kind = CONFIRM_KIND_YESNO;
                confirm_state = CONFIRM_WAIT;
                action_to_take = selected_action;
                activity_inprogess = false;
                while (confirm_state == CONFIRM_WAIT)
                {
                    sysUsleep(100000);
                }
                activity_inprogess = true;
                selected_action = action_to_take;

                if (confirm_state == CONFIRM_YES)
                {
                    download_and_install = true;
                }
                else
                {
                    goto finish;
                }
            }
        }
        else
        {
            download_and_install = true;
        }
        
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it, index++)
        {
            if (Activities::Stopped())
                break;
            Activities::CountCurrent(index + 1, (uint32_t)files.size());
            sprintf(activity_message, "%s %s", lang_strings[STR_INSTALLING], it->name.c_str());

            if (!it->isDir)
            {
                std::string path = it->path;
                path = Util::ToLower(path);
                if (path.size() > 4 && path.substr(path.size() - 4) == ".pkg")
                {
                    PKGHeader header;
                    memset(&header, 0, sizeof(header));

                    if (RemotePool::CurrentClient()->Head(it->path, (void *)&header, sizeof(header)) == 0)
                        failed++;
                    else
                    {
                        if (header.pkg_magic == PKG_MAGIC)
                        {
                            Activities::ItemCurrent(it->path);
                            if (download_and_install)
                            {
                                if (DownloadAndInstallPkg(it->path, &header) == 0)
                                    failed++;
                                else
                                    success++;
                            }
                            else
                            {
                                std::string url = INSTALLER::getRemoteUrl(it->path, true);

                                if (INSTALLER::InstallRemotePkg(url, &header) == 0)
                                    failed++;
                                else
                                    success++;
                            }
                        }
                        else
                            skipped++;
                    }
                }
                else
                    skipped++;
            }
            else
                skipped++;

            sprintf(status_message, "%s %s = %d, %s = %d, %s = %d", lang_strings[STR_INSTALL],
                    lang_strings[STR_INSTALL_SUCCESS], success, lang_strings[STR_INSTALL_FAILED], failed,
                    lang_strings[STR_INSTALL_SKIPPED], skipped);
        }
    finish:
        activity_inprogess = false;
        multi_selected_remote_files.clear();
        Windows::SetModalMode(false);

        return NULL;
    }

    void InstallRemotePkgs()
    {
        sprintf(status_message, "%s", "");
        int res = pthread_create(&bk_activity_thid, NULL, InstallRemotePkgsThread, NULL);
        if (res != 0)
        {
            activity_inprogess = false;
            file_transfering = false;
            multi_selected_remote_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *InstallLocalPkgsThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        int failed = 0;
        int success = 0;
        int skipped = 0;
        int ret;

        std::vector<DirEntry> files;
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_local_file);

        uint32_t index = 0;
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it, index++)
        {
            if (Activities::Stopped())
                break;
            Activities::CountCurrent(index + 1, (uint32_t)files.size());
            sprintf(activity_message, "%s %s", lang_strings[STR_INSTALLING], it->name.c_str());

            if (!it->isDir)
            {
                std::string lower_path = it->path;
                lower_path = Util::ToLower(lower_path);
                if (Util::EndsWith(lower_path,".pkg"))
                {
                    PKGHeader header;
                    memset(&header, 0, sizeof(header));
                    if (FS::Head(it->path, (void *)&header, sizeof(header)) == 0)
                        failed++;
                    else
                    {
                        if (header.pkg_magic == PKG_MAGIC)
                        {
                            Activities::ItemCurrent(it->path);
                            if ((ret = INSTALLER::InstallLocalPkg(it->path, &header)) <= 0)
                            {
                                if (ret == -1)
                                {
                                    sprintf(activity_message, "%s - %s", it->name.c_str(), lang_strings[STR_INSTALL_FROM_DATA_MSG]);
                                    Activities::MessageCurrent(activity_message);
                                    sysUsleep(3000000);
                                }
                                else if (ret == -2)
                                {
                                    sprintf(activity_message, "%s - %s", it->name.c_str(), lang_strings[STR_ALREADY_INSTALLED_MSG]);
                                    Activities::MessageCurrent(activity_message);
                                    sysUsleep(3000000);
                                }
                                failed++;
                            }
                            else
                                success++;
                        }
                        else
                            skipped++;
                    }
                }
                else
                    skipped++;
            }
            else
                skipped++;

            sprintf(status_message, "%s %s = %d, %s = %d, %s = %d", lang_strings[STR_INSTALL],
                    lang_strings[STR_INSTALL_SUCCESS], success, lang_strings[STR_INSTALL_FAILED], failed,
                    lang_strings[STR_INSTALL_SKIPPED], skipped);
        }
        activity_inprogess = false;
        multi_selected_local_files.clear();
        Windows::SetModalMode(false);

        return NULL;
    }

    void InstallLocalPkgs()
    {
        sprintf(status_message, "%s", "");
        int res = pthread_create(&bk_activity_thid, NULL, InstallLocalPkgsThread, NULL);
        if (res != 0)
        {
            activity_inprogess = false;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *ExtractZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        FS::MkDirs(target.c_str());
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;
            if (!it->isDir)
            {
                Activities::ItemCurrent("\"" + it->path + "\" to \"" + target + "\"");
                int ret = ZipUtil::Extract(*it, target.c_str());
                if (ret == 0)
                {
                    sprintf(status_message, "%s %s", lang_strings[STR_FAILED_TO_EXTRACT], it->name.c_str());
                    sysUsleep(100000);
                }
            }
        }
        activity_inprogess = false;
        multi_selected_local_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void ExtractLocalZips()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_local_file);
        job->target = extract_zip_folder;

        int res = pthread_create(&bk_activity_thid, NULL, ExtractZipThread, job);
        if (res != 0)
        {
            delete job;
            file_transfering = false;
            activity_inprogess = false;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *ExtractRemoteZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }

        FS::MkDirs(target.c_str());
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;
            if (!it->isDir)
            {
                Activities::ItemCurrent("\"" + it->path + "\" to \"" + target + "\"");
                int ret = ZipUtil::Extract(*it, target.c_str(), RemotePool::CurrentClient());
                if (ret == 0)
                {
                    sprintf(status_message, "%s %s", lang_strings[STR_FAILED_TO_EXTRACT], it->name.c_str());
                    sysUsleep(100000);
                }
            }
        }
        activity_inprogess = false;
        multi_selected_remote_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;

        return NULL;
    }

    void ExtractRemoteZips()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        if (multi_selected_remote_files.size() > 0)
            std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_remote_file);
        job->target = extract_zip_folder;

        int res = pthread_create(&bk_activity_thid, NULL, ExtractRemoteZipThread, job);
        if (res != 0)
        {
            delete job;
            file_transfering = false;
            activity_inprogess = false;
            multi_selected_remote_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *MakeZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_COMPRESS, STR_COMPRESSING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        struct zip *zf = zip_open(target.c_str(), ZIP_CREATE, NULL);
        if (zf != NULL)
        {
            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                if (Activities::Stopped())
                    break;

                Activities::ItemCurrent("\"" + it->path + "\" to \"" + target + "\"");
                int res = ZipUtil::ZipAddPath(zf, it->path, it->directory.size()+1);
                if (res <= 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_ERROR_CREATE_ZIP]);
                    sysUsleep(1000000);
                }
            }
            zip_close(zf);
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_ERROR_CREATE_ZIP]);
        }
        activity_inprogess = false;
        multi_selected_local_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;

        return NULL;
    }

    void MakeLocalZip()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_local_file);
        job->target = zip_file_path;

        int res = pthread_create(&bk_activity_thid, NULL, MakeZipThread, job);
        if (res != 0)
        {
            delete job;
            file_transfering = false;
            activity_inprogess = false;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
        }
    }

    RemoteClient *CreateRemoteClient(RemoteSettings *settings)
    {
        if (strncmp(settings->server, "webdavs://", 10) == 0 || strncmp(settings->server, "webdav://", 9) == 0)
            return new WebDAVClient();

        if (strncmp(settings->server, "https://", 8) == 0 || strncmp(settings->server, "http://", 7) == 0)
        {
            if (strcmp(settings->http_server_type, HTTP_SERVER_APACHE) == 0)
                return new ApacheClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_MS_IIS) == 0)
                return new IISClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_NGINX) == 0)
                return new NginxClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_NPX_SERVE) == 0)
                return new NpxServeClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_RCLONE) == 0)
                return new RCloneClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_ARCHIVEORG) == 0)
                return new ArchiveOrgClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_MYRIENT) == 0)
                return new MyrientClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
                return new GithubClient();
            return nullptr;
        }

        if (strncmp(settings->server, "smb://", 6) == 0)
            return new SmbClient();

        if (strncmp(settings->server, "nfs://", 6) == 0)
            return new NfsClient();

        if (strncmp(settings->server, "ftp://", 6) == 0)
        {
            FtpClient *client = new FtpClient();
            client->SetConnmode(FtpClient::pasv);
            client->SetCallbackBytes(1);
            client->SetCallbackXferFunction(FtpCallback);
            // The callback reports progress for this instance's transfer.
            client->SetCallbackArg(client);
            return client;
        }

        return nullptr;
    }

    void Connect()
    {
        CONFIG::SaveConfig();

        // Drop any idle pooled sessions and the previous browsing client before
        // opening the new site.
        RemotePool::Clear();
        if (remoteclient != nullptr)
        {
            remoteclient->Quit();
            delete remoteclient;
            remoteclient = nullptr;
        }

        remoteclient = CreateRemoteClient(remote_settings);
        if (remoteclient == nullptr)
        {
            sprintf(status_message, "%s", lang_strings[STR_PROTOCOL_NOT_SUPPORTED]);
            selected_action = ACTION_NONE;
            return;
        }

        if (remoteclient->Connect(remote_settings->server, remote_settings->username, remote_settings->password))
        {
            RefreshRemoteFiles(false);

            /* if (remoteclient->clientType() == CLIENT_TYPE_FTP)
            {
                int res = pthread_create(&ftp_keep_alive_thid, NULL, KeepAliveThread, NULL);
            } */
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAIL_TIMEOUT_MSG], remoteclient->LastResponse());
            if (remoteclient != nullptr)
            {
                remoteclient->Quit();
                delete remoteclient;
                remoteclient = nullptr;
            }
        }
        if (selected_action != ACTION_APPLY_REMOTE_NATIVE_FILTER)
            selected_action = ACTION_NONE;
    }

    void Disconnect()
    {
        RemotePool::Clear();
        if (remoteclient != nullptr)
        {
            if (remoteclient->IsConnected())
                remoteclient->Quit();
            multi_selected_remote_files.clear();
            remote_files.clear();
            sprintf(status_message, "%s", "");
            delete remoteclient;
            remoteclient = nullptr;
        }
    }

    void SelectAllLocalFiles()
    {
        for (int i = 0; i < local_files.size(); i++)
        {
            if (local_files[i].name != "..")
                multi_selected_local_files.insert(local_files[i]);
        }
    }

    void SelectAllRemoteFiles()
    {
        for (int i = 0; i < remote_files.size(); i++)
        {
            if (remote_files[i].name != "..")
                multi_selected_remote_files.insert(remote_files[i]);
        }
    }

    void *KeepAliveThread(void *argp)
    {
        long idle;
        while (RemotePool::CurrentClient() != nullptr && RemotePool::CurrentClient()->clientType() == CLIENT_TYPE_FTP && RemotePool::CurrentClient()->IsConnected())
        {
            FtpClient *client = (FtpClient *)RemotePool::CurrentClient();
            idle = client->GetIdleTime();
            if (idle > 60000000)
            {
                if (!client->Ping())
                {
                    client->Quit();
                    sprintf(status_message, "%s", lang_strings[STR_REMOTE_TERM_CONN_MSG]);
                    return NULL;
                }
            }
            sysUsleep(500000);
        }
        return NULL;
    }

    int CopyOrMoveLocalFile(const char *src, const char *dest, bool isCopy)
    {
        int ret;
        if (Activities::OverwriteType() == OVERWRITE_PROMPT && FS::FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && FS::FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (confirm_state == CONFIRM_YES)
        {
            prev_tick = Util::GetTick();
            if (isCopy)
                return FS::Copy(src, dest);
            else
                return FS::Move(src, dest);
        }

        return 1;
    }

    int CopyOrMove(const DirEntry &src, const char *dest, bool isCopy)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            if (!isCopy && !FS::FolderExists(dest))
            {
                errno = 0;
                int ret = rename(src.path.c_str(), dest);
                if (ret != 0 && errno != EXDEV && errno != EEXIST)
                {
                    return 0;
                }
            }

            std::vector<DirEntry> entries = FS::ListDir(src.path, &err);
            FS::MkDirs(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + entries[i].name.size() + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name.c_str());

                if (entries[i].isDir)
                {
                    if (entries[i].name == "..")
                    {
                        free(new_path);
                        continue;
                    }

                    ret = CopyOrMove(entries[i], new_path, isCopy);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    Activities::ItemCurrent(entries[i].path);
                    snprintf(activity_message, 1024, "%s %s", isCopy ? lang_strings[STR_COPYING] : lang_strings[STR_MOVING], entries[i].path.c_str());
                    bytes_to_download = entries[i].file_size;
                    bytes_transfered = 0;
                    prev_tick = Util::GetTick();
                    ret = CopyOrMoveLocalFile(entries[i].path.c_str(), new_path, isCopy);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", isCopy ? lang_strings[STR_FAIL_COPY_MSG] : lang_strings[STR_FAIL_MOVE_MSG], entries[i].path.c_str());
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }

            if (!isCopy && FS::FolderExists(src.path))
            {
                FS::RmDir(src.path);
            }
        }
        else
        {
            int path_length = strlen(dest) + src.name.size() + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name.c_str());
            Activities::ItemCurrent(src.path);
            snprintf(activity_message, 1024, "%s %s", isCopy ? lang_strings[STR_COPYING] : lang_strings[STR_MOVING], src.name.c_str());
            bytes_to_download = src.file_size;
            ret = CopyOrMoveLocalFile(src.path.c_str(), new_path, isCopy);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", isCopy ? lang_strings[STR_FAIL_COPY_MSG] : lang_strings[STR_FAIL_MOVE_MSG], src.name.c_str());
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    static bool LocalPathExists(const std::string &path)
    {
        return FS::FileExists(path) || FS::FolderExists(path);
    }

    // Copying an item into its own directory must not overwrite the source.
    // Like the ps4 client, create "name (2).ext", "name (3).ext", ...
    static std::string UniqueLocalName(const std::string &dir, const std::string &name)
    {
        std::string sep = FS::hasEndSlash(dir.c_str()) ? "" : "/";
        if (!LocalPathExists(dir + sep + name))
            return name;

        size_t dot = name.find_last_of('.');
        std::string base = (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
        std::string ext = (dot == std::string::npos || dot == 0) ? "" : name.substr(dot);

        for (int index = 2; index < 10000; index++)
        {
            char candidate[512];
            snprintf(candidate, sizeof(candidate), "%s (%d)%s", base.c_str(), index, ext.c_str());
            if (!LocalPathExists(dir + sep + candidate))
                return std::string(candidate);
        }

        return name;
    }

    void *MoveLocalFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_MOVE, STR_MOVING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        file_transfering = true;
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (it->directory == target)
                continue;

            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path.c_str(), it->path.size()) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_MOVE_TO_SUBDIR_MSG]);
                    continue;
                }
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name.c_str());
                CopyOrMove(*it, new_dir, false);
            }
            else
            {
                CopyOrMove(*it, target.c_str(), false);
            }
        }
        activity_inprogess = false;
        file_transfering = false;
        local_paste_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return nullptr;
    }

    void MoveLocalFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(local_paste_files.begin(), local_paste_files.end());
        job->target = local_directory;

        int res = pthread_create(&bk_activity_thid, NULL, MoveLocalFilesThread, job);
        if (res != 0)
        {
            delete job;
            file_transfering = false;
            activity_inprogess = false;
            local_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *CopyLocalFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_COPY, STR_COPYING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        file_transfering = true;
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            bool same_folder = (it->directory == target);
            std::string dest_name = it->name;
            if (same_folder)
                dest_name = UniqueLocalName(target, it->name);

            std::string new_path = target +
                                   (FS::hasEndSlash(target.c_str()) ? "" : "/") + dest_name;

            if (it->isDir)
            {
                if (!same_folder && strncmp(target.c_str(), it->path.c_str(), it->path.size()) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_COPY_TO_SUBDIR_MSG]);
                    continue;
                }
                CopyOrMove(*it, new_path.c_str(), true);
            }
            else if (same_folder)
            {
                CopyOrMoveLocalFile(it->path.c_str(), new_path.c_str(), true);
            }
            else
            {
                CopyOrMove(*it, target.c_str(), true);
            }
        }
        activity_inprogess = false;
        file_transfering = false;
        local_paste_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return nullptr;
    }

    void CopyLocalFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(local_paste_files.begin(), local_paste_files.end());
        job->target = local_directory;

        int res = pthread_create(&bk_activity_thid, NULL, CopyLocalFilesThread, job);
        if (res != 0)
        {
            delete job;
            file_transfering = false;
            activity_inprogess = false;
            local_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    int CopyOrMoveRemoteFile(const std::string &src, const std::string &dest, bool isCopy)
    {
        if (Activities::Stopped())
            return 0;

        int ret;
        if (Activities::OverwriteType() == OVERWRITE_PROMPT && RemotePool::CurrentClient()->FileExists(dest))
        {
            PromptOverwrite(dest.c_str());
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && RemotePool::CurrentClient()->FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (confirm_state == CONFIRM_YES)
        {
            prev_tick = Util::GetTick();
            if (isCopy)
                return RemotePool::CurrentClient()->Copy(src, dest);
            else
                return RemotePool::CurrentClient()->Move(src, dest);
        }
        return 1;
    }

    void *MoveRemoteFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_MOVE, STR_MOVING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        file_transfering = false;
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (it->directory == target)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name.c_str());
            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path.c_str(), it->path.size()) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_MOVE_TO_SUBDIR_MSG]);
                    continue;
                }
            }

            Activities::ItemCurrent(it->path);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_MOVING], it->path.c_str());
            int res = CopyOrMoveRemoteFile(it->path, new_path, false);
            if (res == 0)
                sprintf(status_message, "%s - %s", it->name.c_str(), lang_strings[STR_FAIL_COPY_MSG]);
        }
        activity_inprogess = false;
        file_transfering = false;
        remote_paste_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return nullptr;
    }

    void MoveRemoteFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(remote_paste_files.begin(), remote_paste_files.end());
        job->target = remote_directory;

        int res = pthread_create(&bk_activity_thid, NULL, MoveRemoteFilesThread, job);
        if (res != 0)
        {
            delete job;
            file_transfering = false;
            activity_inprogess = false;
            remote_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    int CopyRemotePath(const DirEntry &src, const char *dest)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = RemotePool::CurrentClient()->ListDir(src.path);
            RemotePool::CurrentClient()->Mkdir(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + entries[i].name.size() + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name.c_str());

                if (entries[i].isDir)
                {
                    if (entries[i].name == "..")
                        continue;

                    RemotePool::CurrentClient()->Mkdir(new_path);
                    ret = CopyRemotePath(entries[i], new_path);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    Activities::ItemCurrent(entries[i].path);
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_COPYING], entries[i].path.c_str());
                    bytes_to_download = entries[i].file_size;
                    bytes_transfered = 0;
                    prev_tick = Util::GetTick();
                    ret = CopyOrMoveRemoteFile(entries[i].path, new_path, true);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_COPY_MSG], entries[i].path.c_str());
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + src.name.size() + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name.c_str());
            Activities::ItemCurrent(src.path);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_COPYING], src.name.c_str());
            ret = CopyOrMoveRemoteFile(src.path, new_path, true);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_COPY_MSG], src.name.c_str());
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *CopyRemoteFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_COPY, STR_COPYING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        file_transfering = false;
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (it->directory == target)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name.c_str());
            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path.c_str(), it->path.size()) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_COPY_TO_SUBDIR_MSG]);
                    continue;
                }
                Activities::ItemCurrent(it->path);
                int res = CopyRemotePath(*it, new_path);
                if (res == 0)
                    sprintf(status_message, "%s - %s", it->name.c_str(), lang_strings[STR_FAIL_COPY_MSG]);
            }
            else
            {
                Activities::ItemCurrent(it->path);
                int res = CopyRemotePath(*it, target.c_str());
                if (res == 0)
                    sprintf(status_message, "%s - %s", it->name.c_str(), lang_strings[STR_FAIL_COPY_MSG]);
            }
        }
        activity_inprogess = false;
        file_transfering = false;
        remote_paste_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return nullptr;
    }

    void CopyRemoteFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(remote_paste_files.begin(), remote_paste_files.end());
        job->target = remote_directory;

        int res = pthread_create(&bk_activity_thid, NULL, CopyRemoteFilesThread, job);
        if (res != 0)
        {
            delete job;
            file_transfering = false;
            activity_inprogess = false;
            remote_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    /*
    int DownloadAndInstallPkg(const std::string &filename, pkg_header *header)
    {
        char local_file[2000];
        OrbisDateTime now;
        OrbisTick tick;
        sceRtcGetCurrentClockLocalTime(&now);
        sceRtcGetTick(&now, &tick);
        sprintf(local_file, "%s/%lu.pkg", temp_folder, tick.mytick);

        sprintf(activity_message, "%s %s to %s", lang_strings[STR_DOWNLOADING], filename.c_str(), local_file);
        RemotePool::CurrentClient()->Size(filename, &bytes_to_download);
        bytes_transfered = 0;
        file_transfering = true;
        int ret = RemotePool::CurrentClient()->Get(local_file, filename);
        if (ret == 0)
            return 0;

        return INSTALLER::InstallLocalPkg(local_file, header, true);
        return 0;
    }
    */

    void CreateLocalFile(char *filename)
    {
        std::string new_file = FS::GetPath(local_directory, filename);
        std::string temp_file = new_file;
        int i = 1;
        while (true)
        {
            if (!FS::FileExists(temp_file))
                break;
            temp_file = new_file + "." + Util::ToString(i);
            i++;
        }
        int f = FS::Create(temp_file);
        if (f >= 0)
            FS::Close(f);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", temp_file.c_str());
    }

    void CreateRemoteFile(char *filename)
    {
        std::string new_file = FS::GetPath(remote_directory, filename);
        std::string temp_file = new_file;
        int i = 1;
        while (true)
        {
            if (!RemotePool::CurrentClient()->FileExists(temp_file))
                break;
            temp_file = new_file + "." + Util::ToString(i);
            i++;
        }

        u64 sec, usec;
        sysGetCurrentTime(&sec, &usec);
        std::string local_tmp = std::string(DATA_PATH) + "/" + Util::ToString(sec);
        int f = FS::Create(local_tmp);
        if (f >= 0)
            FS::Close(f);
        RemotePool::CurrentClient()->Put(local_tmp, temp_file);
        FS::Rm(local_tmp);
        RefreshRemoteFiles(false);
        sprintf(remote_file_to_select, "%s", temp_file.c_str());
    }

    // ---------- client-parameterized remote tree helpers (web server) ----------
    // The native equivalents above read RemotePool::CurrentClient() and the
    // activity/status globals, which HTTP worker threads must not touch; the
    // helpers here take the client explicitly and only use it.

    // Depth cap for remote tree walks (a symlink loop would otherwise recurse
    // until the stack dies), same as the local CopyTree/MoveTree.
    static const int kMaxRemoteTreeDepth = 64;

    static std::string RemoteChildPath(const std::string &folder, const std::string &name)
    {
        std::string path = folder;
        if (!path.empty() && path[path.size() - 1] != '/')
            path += "/";
        return path + name;
    }

    static bool IsSelfOrParentEntry(const std::string &name)
    {
        return strcmp(name.c_str(), ".") == 0 || strcmp(name.c_str(), "..") == 0;
    }

    bool DeleteRemoteTree(RemoteClient *client, const std::string &path, int depth)
    {
        if (client == nullptr || depth > kMaxRemoteTreeDepth)
            return false;

        // The walk happens here instead of the client's own Rmdir(path, true):
        // those implementations write to the native activity/status globals.
        std::vector<DirEntry> entries = client->ListDir(path);
        for (size_t i = 0; i < entries.size(); i++)
        {
            const DirEntry &entry = entries[i];
            if (IsSelfOrParentEntry(entry.name))
                continue;

            if (entry.isDir)
            {
                if (!DeleteRemoteTree(client, entry.path, depth + 1))
                    return false;
            }
            else if (!client->Delete(entry.path))
            {
                return false;
            }
        }

        // recursive=true on purpose: the clients' Rmdir(path, false) walk
        // DELEs the ".." entry — whose path points at the folder itself —
        // and fails on it. The walk above has already emptied the folder, so
        // the recursive branch just skips ".." and removes it.
        return client->Rmdir(path, true) != 0;
    }

    bool CopyRemoteTree(RemoteClient *client, const std::string &src, const std::string &dest, bool is_dir, int depth)
    {
        if (client == nullptr || depth > kMaxRemoteTreeDepth)
            return false;

        if (!is_dir)
        {
            // Only WebDAV has a server-side Copy, so every other writable
            // client streams the file through a local staging file.
            const std::string stage = FS::CreateTempFile("web_remote");
            if (stage.empty())
                return false;

            const bool ok = client->Get(stage, src) != 0 && client->Put(stage, dest) != 0;
            FS::Rm(stage);
            return ok;
        }

        if (!client->Mkdir(dest))
            return false;

        std::vector<DirEntry> entries = client->ListDir(src);
        for (size_t i = 0; i < entries.size(); i++)
        {
            const DirEntry &entry = entries[i];
            if (IsSelfOrParentEntry(entry.name))
                continue;

            if (!CopyRemoteTree(client, entry.path, RemoteChildPath(dest, entry.name), entry.isDir, depth + 1))
                return false;
        }
        return true;
    }

    bool CopyLocalToRemoteTree(RemoteClient *client, const std::string &src, const std::string &dest, bool is_dir, int depth)
    {
        if (client == nullptr || depth > kMaxRemoteTreeDepth)
            return false;

        if (!is_dir)
            return client->Put(src, dest) != 0;

        if (!client->Mkdir(dest))
            return false;

        int err = 0;
        std::vector<DirEntry> entries = FS::ListDir(src, &err);
        if (err)
            return false;

        for (size_t i = 0; i < entries.size(); i++)
        {
            const DirEntry &entry = entries[i];
            if (!entry.selectable || IsSelfOrParentEntry(entry.name))
                continue;

            if (!CopyLocalToRemoteTree(client, entry.path, RemoteChildPath(dest, entry.name), entry.isDir, depth + 1))
                return false;
        }
        return true;
    }

}
