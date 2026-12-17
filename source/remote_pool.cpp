#include <errno.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

extern "C" {
#include <pthread.h>
}

#include <chrono>
#include <map>
#include <string>
#include <vector>

#include "remote_pool.h"
#include "actions.h"

namespace
{
    // The platform libstdc++ has no thread support, so the pool synchronizes
    // with raw pthreads like the rest of the client.
    pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t pool_cv = PTHREAD_COND_INITIALIZER;
    std::map<std::string, std::vector<RemoteClient *>> pool_idle;
    std::map<RemoteClient *, std::string> pool_key;
    std::map<RemoteClient *, std::chrono::steady_clock::time_point> pool_idle_since;

    const std::chrono::seconds POOL_IDLE_TIMEOUT(60);
    const int POOL_WAIT_SECONDS = 60;
    std::map<std::string, int> pool_checked_out;

    std::string PoolKey(const RemoteSettings &settings)
    {
        return std::string(settings.server) + "|" + settings.username + "|" +
               std::to_string(settings.type) + "|" + settings.http_server_type;
    }
}

namespace RemotePool
{
    static thread_local RemoteClient *tls_client = nullptr;

    RemoteClient *CurrentClient()
    {
        return tls_client != nullptr ? tls_client : remoteclient;
    }

    void SetThreadClient(RemoteClient *client)
    {
        tls_client = client;
    }

    static RemoteClient *AcquireLocked(const RemoteSettings &settings, const std::string &key);

    // Waits until the site has room for another checked-out client; the mutex
    // must be held. A leaked connection must not deadlock the site, so the
    // wait is bounded. The platform's timed wait compares against wall-clock
    // time, so the deadline comes from gettimeofday.
    static bool WaitSlotLocked(const std::string &key)
    {
        if (pool_checked_out[key] < POOL_MAX_CHECKED_OUT)
            return true;

        struct timeval now;
        gettimeofday(&now, NULL);
        struct timespec deadline;
        deadline.tv_sec = now.tv_sec + POOL_WAIT_SECONDS;
        deadline.tv_nsec = now.tv_usec * 1000;

        while (pool_checked_out[key] >= POOL_MAX_CHECKED_OUT)
        {
            int rc = pthread_cond_timedwait(&pool_cv, &pool_mutex, &deadline);
            if (rc == ETIMEDOUT)
                return pool_checked_out[key] < POOL_MAX_CHECKED_OUT;
            if (rc != 0)
                return false;
        }
        return true;
    }

    RemoteClient *Acquire(const RemoteSettings &settings)
    {
        const std::string key = PoolKey(settings);

        {
            pthread_mutex_lock(&pool_mutex);
            bool slot = WaitSlotLocked(key);
            if (slot)
                pool_checked_out[key]++;
            pthread_mutex_unlock(&pool_mutex);

            if (!slot)
                return nullptr;
        }

        RemoteClient *client = AcquireLocked(settings, key);

        if (client == nullptr)
        {
            pthread_mutex_lock(&pool_mutex);
            if (--pool_checked_out[key] <= 0)
                pool_checked_out.erase(key);
            pthread_cond_broadcast(&pool_cv);
            pthread_mutex_unlock(&pool_mutex);
        }

        return client;
    }

    static RemoteClient *AcquireLocked(const RemoteSettings &settings, const std::string &key)
    {
        while (true)
        {
            RemoteClient *candidate = nullptr;
            std::chrono::steady_clock::time_point idle_since;
            {
                pthread_mutex_lock(&pool_mutex);
                std::vector<RemoteClient *> &idle = pool_idle[key];
                if (!idle.empty())
                {
                    candidate = idle.back();
                    idle.pop_back();

                    std::map<RemoteClient *, std::chrono::steady_clock::time_point>::iterator it =
                        pool_idle_since.find(candidate);
                    if (it != pool_idle_since.end())
                    {
                        idle_since = it->second;
                        pool_idle_since.erase(it);
                    }
                }
                pthread_mutex_unlock(&pool_mutex);
            }

            if (candidate == nullptr)
                break;

            bool usable = candidate->IsConnected();
            if (usable && std::chrono::steady_clock::now() - idle_since >= POOL_IDLE_TIMEOUT)
            {
                // The server may have dropped the session while it was idle.
                usable = candidate->Ping();
            }

            if (usable)
                return candidate;

            candidate->Quit();
            delete candidate;
            pthread_mutex_lock(&pool_mutex);
            pool_key.erase(candidate);
            pthread_mutex_unlock(&pool_mutex);
        }

        RemoteClient *client = Actions::CreateRemoteClient(const_cast<RemoteSettings *>(&settings));
        if (client == nullptr)
            return nullptr;

        if (!client->Connect(settings.server, settings.username, settings.password))
        {
            client->Quit();
            delete client;
            return nullptr;
        }

        {
            pthread_mutex_lock(&pool_mutex);
            pool_key[client] = key;
            pthread_mutex_unlock(&pool_mutex);
        }
        return client;
    }

    void Release(RemoteClient *client, bool healthy)
    {
        if (client == nullptr)
            return;

        std::string key;
        {
            pthread_mutex_lock(&pool_mutex);
            std::map<RemoteClient *, std::string>::iterator it = pool_key.find(client);
            if (it != pool_key.end())
                key = it->second;
            pthread_mutex_unlock(&pool_mutex);
        }

        bool pooled = false;
        // An empty key means the pool was cleared while this caller was busy:
        // the connection belongs to a closed session, so close it.
        if (!key.empty() && healthy && client->IsConnected())
        {
            pthread_mutex_lock(&pool_mutex);
            std::vector<RemoteClient *> &idle = pool_idle[key];
            if (idle.size() < POOL_MAX_PER_SITE)
            {
                idle.push_back(client);
                pool_idle_since[client] = std::chrono::steady_clock::now();
                pooled = true;
            }
            pthread_mutex_unlock(&pool_mutex);
        }

        if (!pooled)
        {
            client->Quit();
            delete client;
            pthread_mutex_lock(&pool_mutex);
            pool_key.erase(client);
            pool_idle_since.erase(client);
            pthread_mutex_unlock(&pool_mutex);
        }

        pthread_mutex_lock(&pool_mutex);
        if (!key.empty() && --pool_checked_out[key] <= 0)
            pool_checked_out.erase(key);
        pthread_cond_broadcast(&pool_cv);
        pthread_mutex_unlock(&pool_mutex);
    }

    std::shared_ptr<RemoteClient> AcquireShared(const RemoteSettings &settings)
    {
        RemoteClient *client = Acquire(settings);
        if (client == nullptr)
            return nullptr;

        return std::shared_ptr<RemoteClient>(client, [](RemoteClient *released)
        {
            Release(released, true);
        });
    }

    void ClearFor(const RemoteSettings &settings)
    {
        const std::string key = PoolKey(settings);
        std::vector<RemoteClient *> closing;

        {
            pthread_mutex_lock(&pool_mutex);
            std::vector<RemoteClient *> &idle = pool_idle[key];
            closing.swap(idle);
            pool_idle.erase(key);

            for (size_t i = 0; i < closing.size(); i++)
            {
                pool_key.erase(closing[i]);
                pool_idle_since.erase(closing[i]);
            }
            pthread_mutex_unlock(&pool_mutex);
        }

        for (size_t i = 0; i < closing.size(); i++)
        {
            closing[i]->Quit();
            delete closing[i];
        }
    }

    void Clear()
    {
        std::map<std::string, std::vector<RemoteClient *>> idle;
        {
            pthread_mutex_lock(&pool_mutex);
            idle.swap(pool_idle);
            pool_key.clear();
            pool_idle_since.clear();
            // Active workers still hold their clients, but they belong to the
            // session being closed and will be deleted when released. Their
            // release will not decrement these counters anymore, so reset them
            // for the next session.
            pool_checked_out.clear();
            pthread_cond_broadcast(&pool_cv);
            pthread_mutex_unlock(&pool_mutex);
        }

        for (std::map<std::string, std::vector<RemoteClient *>>::iterator it = idle.begin(); it != idle.end(); ++it)
        {
            for (size_t i = 0; i < it->second.size(); i++)
            {
                it->second[i]->Quit();
                delete it->second[i];
            }
        }
    }
}