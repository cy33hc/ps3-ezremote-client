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

#define PARALLEL_DOWNLOAD_CHUNK_SIZE (4 * 1024 * 1024)
// Sliding window for the ordered-write queue: at most this many chunks may be
// in flight (downloading or queued) at once. Workers run ahead of the writer
// by up to this many chunks, which bounds memory at cap * chunk size while
// still overlapping downloads with disk writes.
#define PARALLEL_DOWNLOAD_QUEUE_CHUNKS (2 * MAX_PARALLEL_DOWNLOAD_THREADS)

namespace Actions
{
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
        uint64_t total_size;
        uint64_t num_chunks;
        char error[256];  // first failure reason, for the status message
        int fd;           // shared part-file descriptor, opened by the caller
        FILE *state_file; // shared progress sidecar handle, may be nullptr
    };

    struct ParallelPendingChunk
    {
        uint64_t index;
        uint64_t size;
        char *data; // malloc'd chunk buffer
        ParallelPendingChunk *next;
    };

    static pthread_mutex_t parallel_mutex = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t parallel_progress = 0;
    static pthread_mutex_t parallel_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
    static ParallelPendingChunk *parallel_queue_head;
    static uint64_t parallel_queue_count;
    static uint64_t parallel_queue_cap;
    static std::atomic<uint64_t> parallel_next_chunk{0};
    static std::atomic<uint64_t> parallel_next_write{0};
    static std::atomic<bool> parallel_abort{false};

    static char parallel_error[256];

    // Workers that started and can still make progress. A worker that cannot
    // get a pooled connection decrements this on its way out; the job aborts
    // only when the count reaches zero (nobody left to download).
    static std::atomic<int> parallel_workers_alive{0};

    // Parallel worker/writer threads that have not finished yet. The download
    // thread polls this instead of pthread_join: PTE's pthread_join calls
    // sysThreadGetPriority and sysThreadYield in a tight loop for the whole
    // wait, which burns CPU for the entire download when the workers run.
    static std::atomic<int> parallel_threads_running{0};

    // Chunk buffers are reused instead of malloc/free'd per chunk. Newlib's
    // free can trim the heap, so a chunk buffer churned per chunk makes every
    // chunk call the kernel memory mapper (sbrk) while the allocator lock is
    // held, which stalls the UI thread's per-frame allocations.
    static char *parallel_buffer_pool[PARALLEL_DOWNLOAD_QUEUE_CHUNKS + MAX_PARALLEL_DOWNLOAD_THREADS];
    static int parallel_buffer_pool_count = 0;

    static int FtpCallback(int64_t xfered, void *arg)
    {
        bytes_transfered = xfered;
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
        std::vector<DirEntry> files;
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_local_file);

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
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
        snprintf(retry_message, 256, "%s (%d/%d)", lang_strings[STR_RETRYING], retry, total_retries);
    }

    static void SetResumeMessage(uint64_t downloaded)
    {
        if (downloaded >= 1024ull * 1024ull * 1024ull)
            snprintf(retry_message, 256, "%s (%.2f GB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / (1024.0 * 1024.0 * 1024.0));
        else if (downloaded >= 1024ull * 1024ull)
            snprintf(retry_message, 256, "%s (%.2f MB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / (1024.0 * 1024.0));
        else if (downloaded >= 1024ull)
            snprintf(retry_message, 256, "%s (%.2f KB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / 1024.0);
        else
            snprintf(retry_message, 256, "%s (%llu B)", lang_strings[STR_RESUMING_DOWNLOAD], (unsigned long long)downloaded);
    }

    // Downloads into "<dest>.part" and resumes from its current size when a
    // previous attempt was interrupted. The partial file is kept on failure.
    static int DownloadFileResumable(const char *src, const char *dest, uint64_t total_size)
    {
        RemoteClient *client = RemotePool::CurrentClient();
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        int attempts = remote_settings->transfer_retries + 1;

        int64_t existing_part = FS::GetSize(part);
        if (existing_part > 0 && (uint64_t)existing_part < total_size)
            SetResumeMessage((uint64_t)existing_part);
        else
            retry_message[0] = '\0';

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (stop_activity)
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
                return ret;
            }

            FS::MkDirs(dest_path, true);
            client->Get(part, src, offset);
            int64_t after = FS::GetSize(part);
            if (after == (int64_t)total_size)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                retry_message[0] = '\0';
                return ret;
            }

            if (stop_activity)
                return 0;

            if (attempt + 1 < attempts)
            {
                SetRetryMessage(attempt + 1, remote_settings->transfer_retries);
                sysUsleep(1000000);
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

    static void ParallelProgressAdd(uint64_t bytes)
    {
        pthread_mutex_lock(&parallel_mutex);
        parallel_progress += bytes;
        bytes_transfered = (int64_t)parallel_progress;
        pthread_mutex_unlock(&parallel_mutex);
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

    static void ParallelSetRetryMessage(int retry, int total_retries)
    {
        pthread_mutex_lock(&parallel_mutex);
        SetRetryMessage(retry, total_retries);
        pthread_mutex_unlock(&parallel_mutex);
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

    // Producer: claims chunks out of order, downloads them, and publishes each
    // finished chunk to the ordered-write queue. Publishing never waits for
    // the writer - the assignment window guarantees room - so a worker only
    // ever pauses while the writer is that far behind, and it claims the next
    // chunk immediately otherwise.
    static void *ParallelChunkThreadBody(void *argp)
    {
        ParallelJob *job = (ParallelJob *)argp;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            // A worker that cannot get a connection only costs throughput:
            // the surviving workers claim every remaining chunk between them.
            // Abort the job only when no worker is left to make progress.
            if (parallel_workers_alive.fetch_sub(1) == 1)
            {
                ParallelJobError(job, "no connection available for a worker");
                ParallelStop();
            }
            return nullptr;
        }

        RemoteClient *client = RemotePool::CurrentClient();

        // Declared after thread_client so the callback is restored before the
        // pooled client is released back to the pool.
        FtpXferCallbackGuard xfercb_guard(client);

        const uint64_t chunk_size = PARALLEL_DOWNLOAD_CHUNK_SIZE;
        const int attempts = remote_settings->transfer_retries + 1;
        char *buffer = nullptr; // allocated per chunk; handed to the queue when published

        while (!stop_activity && !parallel_abort)
        {
            if (buffer == nullptr)
            {
                buffer = ParallelTakeBuffer();
                if (buffer == nullptr)
                    buffer = (char *)malloc(chunk_size);
                if (buffer == nullptr)
                {
                    ParallelJobError(job, "worker out of memory (%lluKiB chunk)",
                                     (unsigned long long)(chunk_size / 1024));
                    ParallelStop();
                    break;
                }
            }

            uint64_t index;
            {
                pthread_mutex_lock(&parallel_queue_mutex);
                // Sliding window: never claim more chunks than the writer can
                // still absorb, so publishing a downloaded chunk never waits.
                // Poll with a short sleep instead of a condition variable:
                // pte's condvar uses a single wakeup token (baton) scheme
                // that loses wakeups when several threads wait on the cond.
                while (!parallel_abort && !stop_activity &&
                       parallel_next_chunk.load() - parallel_next_write.load() >= parallel_queue_cap)
                {
                    pthread_mutex_unlock(&parallel_queue_mutex);
                    sysUsleep(1000);
                    pthread_mutex_lock(&parallel_queue_mutex);
                }

                if (parallel_abort || stop_activity)
                {
                    pthread_mutex_unlock(&parallel_queue_mutex);
                    break;
                }

                index = parallel_next_chunk.fetch_add(1);
                pthread_mutex_unlock(&parallel_queue_mutex);
            }

            if (index >= job->num_chunks)
                break;

            uint64_t offset = index * chunk_size;
            uint64_t to_read = MIN(chunk_size, job->total_size - offset);

            bool downloaded = false;
            for (int attempt = 0; attempt < attempts; attempt++)
            {
                if (stop_activity || parallel_abort)
                    break;

                if (client->GetRange(job->src, buffer, to_read, offset) == 1)
                {
                    downloaded = true;
                    break;
                }

                ParallelJobError(job, "chunk %llu at %llu: %s",
                                 (unsigned long long)index, (unsigned long long)offset, client->LastResponse());
                if (attempt + 1 < attempts)
                {
                    ParallelSetRetryMessage(attempt + 1, remote_settings->transfer_retries);
                    sysUsleep(1000000);
                }
            }

            if (!downloaded)
            {
                ParallelStop(); // in-order writes: a missing chunk cannot be skipped
                break;
            }

            ParallelProgressAdd(to_read);

            // Publish the chunk to the ordered-write queue. The window
            // guarantee means there is always room, so this never blocks on
            // the writer; the worker then claims the next chunk right away.
            bool published = false;
            {
                pthread_mutex_lock(&parallel_queue_mutex);
                if (!parallel_abort && !stop_activity)
                {
                    ParallelPendingChunk *node = (ParallelPendingChunk *)malloc(sizeof(ParallelPendingChunk));
                    if (node != nullptr)
                    {
                        node->index = index;
                        node->size = to_read;
                        node->data = buffer;

                        // Keep the queue sorted by index so the writer can
                        // always pop the next chunk to land.
                        ParallelPendingChunk **link = &parallel_queue_head;
                        while (*link != nullptr && (*link)->index < index)
                            link = &(*link)->next;
                        node->next = *link;
                        *link = node;
                        parallel_queue_count++;

                        buffer = nullptr; // the queue owns the chunk now
                        published = true;
                    }
                }
                pthread_mutex_unlock(&parallel_queue_mutex);
            }

            if (!published)
            {
                if (parallel_abort || stop_activity)
                    break; // chunk dropped; the writer frees the queue

                ParallelJobError(job, "worker out of memory (queue node)");
                ParallelStop();
                break;
            }
        }

        // Non-null only when the chunk never reached the queue; keep it for
        // the next job instead of returning it to the allocator.
        ParallelReturnBuffer(buffer);
        return nullptr;
    }

    static void *ParallelChunkThread(void *argp)
    {
        void *ret = ParallelChunkThreadBody(argp);
        ParallelThreadDone();
        return ret;
    }

    // Consumer: lands the queued chunks strictly in order. It blocks on the
    // queue until the next chunk to write has been published, then writes it
    // without holding the lock, so downloads keep flowing while the disk is
    // busy and the download threads are never held up by write ordering.
    static void *ParallelWriterThreadBody(void *argp)
    {
        ParallelJob *job = (ParallelJob *)argp;
        const uint64_t chunk_size = PARALLEL_DOWNLOAD_CHUNK_SIZE;

        while (!stop_activity && !parallel_abort)
        {
            ParallelPendingChunk *node = nullptr;
            {
                pthread_mutex_lock(&parallel_queue_mutex);
                while (!parallel_abort && !stop_activity &&
                       parallel_next_write.load() < job->num_chunks &&
                       (parallel_queue_head == nullptr ||
                        parallel_queue_head->index > parallel_next_write.load()))
                {
                    pthread_mutex_unlock(&parallel_queue_mutex);
                    sysUsleep(1000);
                    pthread_mutex_lock(&parallel_queue_mutex);
                }

                if (parallel_abort || stop_activity || parallel_next_write.load() >= job->num_chunks)
                {
                    pthread_mutex_unlock(&parallel_queue_mutex);
                    break;
                }

                // The list is sorted and nothing below next_write is ever
                // queued, so the head is exactly the chunk being waited for.
                node = parallel_queue_head;
                parallel_queue_head = node->next;
                parallel_queue_count--;
                pthread_mutex_unlock(&parallel_queue_mutex);
            }

            uint64_t index = node->index;
            uint64_t offset = index * chunk_size;

            // Write the chunk with plain write() on the part-file descriptor,
            // which is what libstdc++'s ofstream does under the hood: it
            // bypasses newlib's stdio (FILE) buffer layer, which is much
            // slower on this filesystem. A short write is retried.
            int wrote = 0;
            while (wrote < (int)node->size)
            {
                ssize_t n = write(job->fd, node->data + wrote, node->size - (uint64_t)wrote);
                if (n <= 0)
                {
                    wrote = -1;
                    break;
                }
                wrote += (int)n;
            }

            if (wrote != (int)node->size)
            {
                ParallelJobError(job, "chunk %llu at %llu: write failed: %s",
                                 (unsigned long long)index, (unsigned long long)offset, strerror(errno));
                ParallelReturnBuffer(node->data);
                free(node);
                ParallelStop();
                break;
            }

            if (job->state_file != nullptr)
            {
                uint64_t completed = index + 1;
                FS::Seek(job->state_file, 0);
                fwrite(&completed, sizeof(completed), 1, job->state_file);
                fflush(job->state_file);
            }

            ParallelReturnBuffer(node->data);
            free(node);

            // The write window just moved: workers paused for room can claim
            // more chunks.
            pthread_mutex_lock(&parallel_queue_mutex);
            parallel_next_write.store(index + 1);
            pthread_mutex_unlock(&parallel_queue_mutex);
        }

        // Drop anything still queued so no chunk buffer leaks (abort/stop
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

        const uint64_t chunk_size = PARALLEL_DOWNLOAD_CHUNK_SIZE;
        uint64_t num_chunks = (total_size + chunk_size - 1) / chunk_size;

        FS::MkDirs(dest_path, true);

        // Resume when a previous parallel run left a state file (the marker
        // that this part file belongs to the parallel layout). The state file
        // is rewritten after every chunk; the part file's size - which grows
        // one whole chunk at a time, in order - is still used as the resume
        // point so a state file that lags a crash cannot claim too much.
        uint64_t start_chunk = 0;
        bool resume = false;
        if (FS::GetSize(state) == (int64_t)sizeof(uint64_t))
        {
            FILE *f = FS::OpenRead(state);
            if (f != nullptr)
            {
                uint64_t state_completed = 0;
                bool state_ok = fread(&state_completed, sizeof(state_completed), 1, f) == 1 &&
                                state_completed <= num_chunks;
                FS::Close(f);

                int64_t part_size = FS::GetSize(part);
                if (state_ok && part_size >= 0)
                {
                    // The state file must never be ahead of the part file.
                    // A partial trailing chunk is not counted, so it is
                    // overwritten on resume.
                    uint64_t on_disk = (uint64_t)part_size >= total_size
                                           ? num_chunks
                                           : (uint64_t)part_size / chunk_size;
                    if (on_disk >= state_completed && on_disk <= num_chunks)
                    {
                        resume = true;
                        start_chunk = on_disk;
                    }
                }
            }
        }

        int part_fd = -1;
        if (resume)
        {
            // Drop any partial trailing chunk so the file ends exactly on a
            // chunk boundary; the writer appends from there.
            int64_t keep = (int64_t)MIN(start_chunk * chunk_size, total_size);
            if (FS::GetSize(part) > keep)
                truncate(part.c_str(), (off_t)keep);

            part_fd = open(part.c_str(), O_WRONLY | O_APPEND);
            if (part_fd < 0)
            {
                // A leftover file that cannot even be opened is discarded
                // and the download starts over.
                FS::Rm(state);
                FS::Rm(part);
                resume = false;
            }
        }

        if (!resume)
        {
            FS::Rm(state);
            FS::Rm(part);

            // No pre-allocation pass: the part file starts empty and grows
            // chunk by chunk as the writer lands the chunks, in order.
            part_fd = open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (part_fd < 0)
            {
                // The filesystem would not hold a new file. Fall back to
                // the single-stream resumable download.
                return DownloadFileResumable(src, dest, total_size);
            }

            // Write the zeroed state file.
            FILE *f = FS::Create(state);
            if (f != nullptr)
            {
                uint64_t zero = 0;
                fwrite(&zero, sizeof(zero), 1, f);
                fflush(f);
                FS::Close(f);
            }
        }

        if (part_fd < 0)
        {
            snprintf(parallel_error, sizeof(parallel_error), "cannot open part file: %s", strerror(errno));
            return 0;
        }

        FILE *state_file = FS::OpenUpdate(state);

        uint64_t already = MIN(start_chunk * chunk_size, total_size);

        if (start_chunk > 0)
            SetResumeMessage(already);
        else
            retry_message[0] = '\0';

        pthread_mutex_lock(&parallel_mutex);
        parallel_progress = already;
        bytes_transfered = (int64_t)already;
        pthread_mutex_unlock(&parallel_mutex);

        parallel_next_chunk = start_chunk;
        parallel_next_write = start_chunk;
        parallel_abort = false;
        parallel_workers_alive.store(0);
        parallel_threads_running.store(0);

        parallel_queue_head = nullptr;
        parallel_queue_count = 0;
        parallel_queue_cap = PARALLEL_DOWNLOAD_QUEUE_CHUNKS;

        ParallelJob job;
        job.src = src;
        job.total_size = total_size;
        job.num_chunks = num_chunks;
        job.error[0] = '\0';
        job.fd = part_fd;
        job.state_file = state_file;

        // Threads are detached; completion is tracked with
        // parallel_threads_running so their resources are released when they
        // exit instead of requiring a join.
        pthread_attr_t thread_attr;
        pthread_attr_init(&thread_attr);
        pthread_attr_setdetachstate(&thread_attr, PTHREAD_CREATE_DETACHED);

        // One writer lands the queued chunks in order; the workers claim and
        // fetch chunks out of order and publish them to the queue. A worker
        // that fails to start only costs throughput: the surviving workers
        // claim every remaining chunk between them.
        pthread_t writer_thread;
        bool writer_ok = false;
        parallel_threads_running.fetch_add(1);
        if (pthread_create(&writer_thread, &thread_attr, ParallelWriterThread, &job) == 0)
            writer_ok = true;
        else
            parallel_threads_running.fetch_sub(1);

        if (!writer_ok)
        {
            // Without the writer nothing can be landed in order. Fall back to
            // the single-stream resumable download; the part file, if any,
            // stays for that path to resume from, while the state file only
            // describes the parallel layout and is dropped.
            close(part_fd);
            if (state_file != nullptr)
                FS::Close(state_file);
            FS::Rm(state);
            pthread_attr_destroy(&thread_attr);
            return DownloadFileResumable(src, dest, total_size);
        }

        int num_workers = 0;
        for (int i = 0; i < num_threads; i++)
        {
            // Claim the worker slot before the thread can run, so a worker
            // that fails to acquire a connection is accounted for even if it
            // wins the race against the next iteration.
            parallel_workers_alive.fetch_add(1);
            parallel_threads_running.fetch_add(1);
            pthread_t worker_thread;
            if (pthread_create(&worker_thread, &thread_attr, ParallelChunkThread, &job) != 0)
            {
                parallel_workers_alive.fetch_sub(1);
                parallel_threads_running.fetch_sub(1);
                continue;
            }
            num_workers++;
        }
        pthread_attr_destroy(&thread_attr);

        // Workers stop once every chunk has been claimed or the job aborts;
        // the writer stops once every chunk has landed or the job aborts.
        // pte's pthread_join busy-polls with sysThreadYield(), and waiting on
        // the pipeline's condition variable would consume wakeups meant for
        // the workers/writer, so poll the completion counter with a short
        // sleep instead.
        while (parallel_threads_running.load() > 0)
            sysUsleep(1000);

        close(part_fd);
        if (state_file != nullptr)
            FS::Close(state_file);

        // Release the chunk buffers that were kept for reuse by this job.
        for (int i = 0; i < parallel_buffer_pool_count; i++)
            free(parallel_buffer_pool[i]);
        parallel_buffer_pool_count = 0;

        bool all_done = (parallel_next_write.load() == num_chunks) && !stop_activity;

        if (all_done)
        {
            int ret = FS::Move(part, dest_path) ? 1 : 0;
            if (ret)
                FS::Rm(state);
            retry_message[0] = '\0';
            return ret;
        }

        // Keep the part file and state file so the next run can resume from
        // the first chunk that is missing.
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

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (stop_activity)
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
                        return 1;
                    }
                }
            }

            if (stop_activity)
                return 0;

            if (attempt + 1 < attempts)
            {
                SetRetryMessage(attempt + 1, remote_settings->transfer_retries);
                sysUsleep(1000000);
            }
        }

        return 0;
    }

    // Only one overwrite question is shown at a time; the answer belongs to the
    // operation that asked it.
    static pthread_mutex_t confirm_mutex = PTHREAD_MUTEX_INITIALIZER;

    // Per-activity snapshot of the overwrite policy, so "always overwrite"
    // only affects the transfer that asked for it. -1 means "not snapshotted
    // yet", so OverwriteType() falls back to the global setting.
    static thread_local int tls_overwrite_type = -1;

    static int OverwriteType()
    {
        return tls_overwrite_type >= 0 ? tls_overwrite_type : overwrite_type;
    }

    static void SetOverwriteType(int type)
    {
        tls_overwrite_type = type;
    }

    static void SnapshotOverwrite()
    {
        tls_overwrite_type = overwrite_type;
    }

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
            SetOverwriteType(OVERWRITE_ALL);
            confirm_state = CONFIRM_YES;
        }
        else if (confirm_state == CONFIRM_CANCEL)
        {
            // Cancel stops the whole transfer: skip this file and abort
            // every remaining file in the current operation.
            stop_activity = true;
            confirm_state = CONFIRM_NO;
        }
        pthread_mutex_unlock(&confirm_mutex);
        return confirm_state == CONFIRM_YES;
    }

    int UploadFile(const char *src, const char *dest)
    {
        int ret;
        retry_message[0] = '\0';
        if (!RemotePool::CurrentClient()->Ping())
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return 0;
        }

        if (OverwriteType() == OVERWRITE_PROMPT && RemotePool::CurrentClient()->FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (OverwriteType() == OVERWRITE_NONE && RemotePool::CurrentClient()->FileExists(dest))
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
        if (stop_activity)
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = FS::ListDir(src.path, &err);
            RemotePool::CurrentClient()->Mkdir(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (stop_activity)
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
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        SnapshotOverwrite();
        file_transfering = true;
        std::vector<DirEntry> files;
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_local_file);

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (it->isDir)
            {
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", remote_directory, FS::hasEndSlash(remote_directory) ? "" : "/", it->name.c_str());
                Upload(*it, new_dir);
            }
            else
            {
                Upload(*it, remote_directory);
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
        int res = pthread_create(&bk_activity_thid, NULL, UploadFilesThread, NULL);
        if (res != 0)
        {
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

        if (OverwriteType() == OVERWRITE_PROMPT && FS::FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (OverwriteType() == OVERWRITE_NONE && FS::FileExists(dest))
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
        if (stop_activity)
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = RemotePool::CurrentClient()->ListDir(src.path);
            FS::MkDirs(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (stop_activity)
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
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        SnapshotOverwrite();
        file_transfering = true;
        std::vector<DirEntry> files;
        if (multi_selected_remote_files.size() > 0)
            std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_remote_file);

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (it->isDir)
            {
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", local_directory, FS::hasEndSlash(local_directory) ? "" : "/", it->name.c_str());
                Download(*it, new_dir);
            }
            else
            {
                Download(*it, local_directory);
            }
        }
        file_transfering = false;
        activity_inprogess = false;
        multi_selected_remote_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        //return nullptr;
        return nullptr;
    }

    void DownloadFiles()
    {
        sprintf(status_message, "%s", "");
        int res = pthread_create(&bk_activity_thid, NULL, DownloadFilesThread, NULL);
        if (res != 0)
        {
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

    void *InstallRemotePkgsThread(void *argp)
    {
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
        
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (stop_activity)
                break;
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

    void *ExtractArchivePkg(void *argp)
    {
        /*
        ssize_t len;
        char *buffer = (char*) malloc(ARCHIVE_TRANSFER_SIZE);

        ArchivePkgInstallData *install_data = (ArchivePkgInstallData*) argp;
        SplitFile *sp = install_data->split_file;

        sp->Open();
        while (!install_data->stop_write_thread)
        {
            len = archive_read_data(install_data->archive_entry->archive, buffer, ARCHIVE_TRANSFER_SIZE);

            if (len == 0)
                break;

            if (len < 0)
            {
                sprintf(status_message, "error archive_read_data('%s')", install_data->archive_entry->filename.c_str());
                break;
            }

            if (sp->Write(buffer, len) != len)
            {
                sprintf(status_message, "error write('%s')", install_data->archive_entry->filename.c_str());
                break;;
            }
        }

        sp->Close();
        free(buffer);
        */
        return NULL;
    }

    void *InstallLocalPkgsThread(void *argp)
    {
        int failed = 0;
        int success = 0;
        int skipped = 0;
        int ret;

        std::vector<DirEntry> files;
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_local_file);

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (stop_activity)
                break;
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
                            if ((ret = INSTALLER::InstallLocalPkg(it->path, &header)) <= 0)
                            {
                                if (ret == -1)
                                {
                                    sprintf(activity_message, "%s - %s", it->name.c_str(), lang_strings[STR_INSTALL_FROM_DATA_MSG]);
                                    sysUsleep(3000000);
                                }
                                else if (ret == -2)
                                {
                                    sprintf(activity_message, "%s - %s", it->name.c_str(), lang_strings[STR_ALREADY_INSTALLED_MSG]);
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
        FS::MkDirs(extract_zip_folder);
        std::vector<DirEntry> files;
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_local_file);

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (stop_activity)
                break;
            if (!it->isDir)
            {
                int ret = ZipUtil::Extract(*it, extract_zip_folder);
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
        int res = pthread_create(&bk_activity_thid, NULL, ExtractZipThread, NULL);
        if (res != 0)
        {
            file_transfering = false;
            activity_inprogess = false;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *ExtractRemoteZipThread(void *argp)
    {
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }

        FS::MkDirs(extract_zip_folder);
        std::vector<DirEntry> files;
        if (multi_selected_remote_files.size() > 0)
            std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_remote_file);

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (stop_activity)
                break;
            if (!it->isDir)
            {
                int ret = ZipUtil::Extract(*it, extract_zip_folder, RemotePool::CurrentClient());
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
        int res = pthread_create(&bk_activity_thid, NULL, ExtractRemoteZipThread, NULL);
        if (res != 0)
        {
            file_transfering = false;
            activity_inprogess = false;
            multi_selected_remote_files.clear();
            Windows::SetModalMode(false);
        }
       
    }

    void *MakeZipThread(void *argp)
    {
        struct zip *zf = zip_open(zip_file_path, ZIP_CREATE, NULL);
        if (zf != NULL)
        {
            std::vector<DirEntry> files;
            if (multi_selected_local_files.size() > 0)
                std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(files));
            else
                files.push_back(selected_local_file);

            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                if (stop_activity)
                    break;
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
        int res = pthread_create(&bk_activity_thid, NULL, MakeZipThread, NULL);
        if (res != 0)
        {
            file_transfering = false;
            activity_inprogess = false;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *InstallUrlPkgThread(void *argp)
    {
        /*
        bytes_transfered = 0;
        sprintf(status_message, "%s", "");
        pkg_header header;
        char filename[2000];
        OrbisDateTime now;
        OrbisTick tick;
        sceRtcGetCurrentClockLocalTime(&now);
        sceRtcGetTick(&now, &tick);
        sprintf(filename, "%s/%lu.pkg", DATA_PATH, tick.mytick);

        std::string full_url = std::string(install_pkg_url.url);
        FileHost *filehost = FileHost::getFileHost(full_url);
        if (!filehost->IsValidUrl())
        {
            sprintf(status_message, "%s", lang_strings[STR_FAIL_TO_OBTAIN_GG_DL_MSG]);
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return NULL;
        }
        full_url = filehost->GetDownloadUrl();
        delete(filehost);

        if (full_url.empty())
        {
            sprintf(status_message, "%s", lang_strings[STR_FAIL_TO_OBTAIN_GG_DL_MSG]);
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return NULL;
        }
        size_t scheme_pos = full_url.find_first_of("://");
        size_t path_pos = full_url.find_first_of("/", scheme_pos + 3);
        std::string host = full_url.substr(0, path_pos);
        std::string path = full_url.substr(path_pos);

        WebDAVClient tmp_client;
        tmp_client.Connect(host.c_str(), install_pkg_url.username, install_pkg_url.password);

        sprintf(activity_message, "%s URL to %s", lang_strings[STR_DOWNLOADING], filename);
        int s = sizeof(pkg_header);
        memset(&header, 0, s);

        int ret = tmp_client.Size(path, &bytes_to_download);
        if (!ret)
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], lang_strings[STR_CANNOT_READ_PKG_HDR_MSG]);
            tmp_client.Quit();
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return NULL;
        }

        file_transfering = 1;
        int is_performed = tmp_client.Get(path, filename);

        if (is_performed == 0)
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], tmp_client.LastResponse());
            tmp_client.Quit();
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return NULL;
        }
        tmp_client.Quit();

        FILE *in = FS::OpenRead(filename);
        if (in == NULL)
        {
            sprintf(status_message, "%s - Error opening temp pkg file - %s", lang_strings[STR_FAILED], filename);
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return NULL;
        }

        FS::Read(in, (void *)&header, s);
        FS::Close(in);
        if (BE32(header.pkg_magic) == PKG_MAGIC)
        {
            int ret;
            if ((ret = INSTALLER::InstallLocalPkg(filename, &header, true)) != 1)
            {
                if (ret == -1)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_INSTALL_FROM_DATA_MSG]);
                    sceKernelUsleep(3000000);
                }
                else if (ret == -2)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_ALREADY_INSTALLED_MSG]);
                    sceKernelUsleep(3000000);
                }
                else if (ret == -3)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_FAIL_INSTALL_TMP_PKG_MSG]);
                    sceKernelUsleep(5000000);
                }
                if (ret != -3 && auto_delete_tmp_pkg)
                    FS::Rm(filename);
            }
        }

        activity_inprogess = false;
        Windows::SetModalMode(false);
        */
        return NULL;
    }

    void InstallUrlPkg()
    {
        /*
        sprintf(status_message, "%s", "");
        int res = pthread_create(&bk_activity_thid, NULL, InstallUrlPkgThread, NULL);
        if (res != 0)
        {
            activity_inprogess = false;
            Windows::SetModalMode(false);
        }
        */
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
        if (OverwriteType() == OVERWRITE_PROMPT && FS::FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (OverwriteType() == OVERWRITE_NONE && FS::FileExists(dest))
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
        if (stop_activity)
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
                if (stop_activity)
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
        SnapshotOverwrite();
        file_transfering = true;
        for (std::vector<DirEntry>::iterator it = local_paste_files.begin(); it != local_paste_files.end(); ++it)
        {
            if (stop_activity)
                break;

            if (it->directory == local_directory)
                continue;

            if (it->isDir)
            {
                if (strncmp(local_directory, it->path.c_str(), it->path.size()) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_MOVE_TO_SUBDIR_MSG]);
                    continue;
                }
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", local_directory, FS::hasEndSlash(local_directory) ? "" : "/", it->name.c_str());
                CopyOrMove(*it, new_dir, false);
            }
            else
            {
                CopyOrMove(*it, local_directory, false);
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
        int res = pthread_create(&bk_activity_thid, NULL, MoveLocalFilesThread, NULL);
        if (res != 0)
        {
            file_transfering = false;
            activity_inprogess = false;
            local_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *CopyLocalFilesThread(void *argp)
    {
        SnapshotOverwrite();
        file_transfering = true;
        for (std::vector<DirEntry>::iterator it = local_paste_files.begin(); it != local_paste_files.end(); ++it)
        {
            if (stop_activity)
                break;

            bool same_folder = (it->directory == local_directory);
            std::string dest_name = it->name;
            if (same_folder)
                dest_name = UniqueLocalName(local_directory, it->name);

            std::string new_path = std::string(local_directory) +
                                   (FS::hasEndSlash(local_directory) ? "" : "/") + dest_name;

            if (it->isDir)
            {
                if (!same_folder && strncmp(local_directory, it->path.c_str(), it->path.size()) == 0)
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
                CopyOrMove(*it, local_directory, true);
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
        int res = pthread_create(&bk_activity_thid, NULL, CopyLocalFilesThread, NULL);
        if (res != 0)
        {
            file_transfering = false;
            activity_inprogess = false;
            local_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    int CopyOrMoveRemoteFile(const std::string &src, const std::string &dest, bool isCopy)
    {
        int ret;
        if (OverwriteType() == OVERWRITE_PROMPT && RemotePool::CurrentClient()->FileExists(dest))
        {
            PromptOverwrite(dest.c_str());
        }
        else if (OverwriteType() == OVERWRITE_NONE && RemotePool::CurrentClient()->FileExists(dest))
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
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        SnapshotOverwrite();
        file_transfering = false;
        for (std::vector<DirEntry>::iterator it = remote_paste_files.begin(); it != remote_paste_files.end(); ++it)
        {
            if (stop_activity)
                break;

            if (it->directory == remote_directory)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", remote_directory, FS::hasEndSlash(remote_directory) ? "" : "/", it->name.c_str());
            if (it->isDir)
            {
                if (strncmp(remote_directory, it->path.c_str(), it->path.size()) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_MOVE_TO_SUBDIR_MSG]);
                    continue;
                }
            }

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
        int res = pthread_create(&bk_activity_thid, NULL, MoveRemoteFilesThread, NULL);
        if (res != 0)
        {
            file_transfering = false;
            activity_inprogess = false;
            remote_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    int CopyRemotePath(const DirEntry &src, const char *dest)
    {
        if (stop_activity)
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = RemotePool::CurrentClient()->ListDir(src.path);
            RemotePool::CurrentClient()->Mkdir(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (stop_activity)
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
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            snprintf(status_message, 1023, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            file_transfering = false;
            activity_inprogess = false;
            Windows::SetModalMode(false);
            return nullptr;
        }
        SnapshotOverwrite();
        file_transfering = false;
        for (std::vector<DirEntry>::iterator it = remote_paste_files.begin(); it != remote_paste_files.end(); ++it)
        {
            if (stop_activity)
                break;

            if (it->directory == remote_directory)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", remote_directory, FS::hasEndSlash(remote_directory) ? "" : "/", it->name.c_str());
            if (it->isDir)
            {
                if (strncmp(remote_directory, it->path.c_str(), it->path.size()) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_COPY_TO_SUBDIR_MSG]);
                    continue;
                }
                int res = CopyRemotePath(*it, new_path);
                if (res == 0)
                    sprintf(status_message, "%s - %s", it->name.c_str(), lang_strings[STR_FAIL_COPY_MSG]);
            }
            else
            {
                int res = CopyRemotePath(*it, remote_directory);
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
        int res = pthread_create(&bk_activity_thid, NULL, CopyRemoteFilesThread, NULL);
        if (res != 0)
        {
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
        FILE* f = FS::Create(temp_file);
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
        FILE *f = FS::Create(local_tmp);
        FS::Close(f);
        RemotePool::CurrentClient()->Put(local_tmp, temp_file);
        FS::Rm(local_tmp);
        RefreshRemoteFiles(false);
        sprintf(remote_file_to_select, "%s", temp_file.c_str());
    }

}
