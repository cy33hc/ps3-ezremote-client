#include <map>
#include <string>
#include <vector>

extern "C" {
#include <pthread.h>
#include <sys/time.h>
}

#include "remote_pool.h"
#include "actions.h"

namespace
{
    // PSL1GHT's libstdc++ has no <mutex>/<condition_variable>; the pool uses
    // the pthread primitives the rest of the client already links against.
    pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t pool_cv = PTHREAD_COND_INITIALIZER;
    std::map<std::string, std::vector<RemoteClient *>> pool_idle;
    std::map<RemoteClient *, std::string> pool_key;

    // Enough to overlap a couple of operations without exhausting the console's
    // session slots.
    const size_t POOL_MAX_PER_SITE = 6;

    // Live (checked out) connections per site: beyond this, callers wait so a
    // burst of requests cannot exhaust the server's session limit.
    // Transfers can hold a slot for minutes; keep enough headroom that
    // browsing and short commands are never starved.
    const int POOL_MAX_CHECKED_OUT = 8;
    std::map<std::string, int> pool_checked_out;

    // Scoped pthread_mutex_lock, mirroring std::lock_guard.
    struct PoolLock
    {
        pthread_mutex_t *m;

        explicit PoolLock(pthread_mutex_t *mutex) : m(mutex)
        {
            pthread_mutex_lock(m);
        }

        ~PoolLock()
        {
            pthread_mutex_unlock(m);
        }

    private:
        PoolLock(const PoolLock &);
        PoolLock &operator=(const PoolLock &);
    };

    // Waits until a checked-out slot frees up or the timeout expires; returns
    // false on timeout. The mutex must be held. Mirrors
    // std::condition_variable::wait_for for the single predicate the pool
    // needs. PSL1GHT's pthread_cond_timedwait compares against wall-clock
    // time (ftime), so the deadline is built from gettimeofday.
    bool WaitCheckedOutSlot(const std::string &key, int seconds)
    {
        struct timeval now;
        gettimeofday(&now, NULL);
        struct timespec deadline;
        deadline.tv_sec = now.tv_sec + seconds;
        deadline.tv_nsec = now.tv_usec * 1000;

        while (pool_checked_out[key] >= POOL_MAX_CHECKED_OUT)
        {
            int rc = pthread_cond_timedwait(&pool_cv, &pool_mutex, &deadline);
            if (rc != 0)
                return false;
        }
        return true;
    }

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

    RemoteClient *Acquire(const RemoteSettings &settings)
    {
        const std::string key = PoolKey(settings);

        {
            PoolLock lock(&pool_mutex);
            // Bounded wait: a leaked connection must not deadlock the site.
            if (!WaitCheckedOutSlot(key, 60))
                return nullptr;
            pool_checked_out[key]++;
        }

        RemoteClient *client = AcquireLocked(settings, key);

        if (client == nullptr)
        {
            PoolLock lock(&pool_mutex);
            if (--pool_checked_out[key] <= 0)
                pool_checked_out.erase(key);
            pthread_cond_broadcast(&pool_cv);
        }

        return client;
    }

    static RemoteClient *AcquireLocked(const RemoteSettings &settings, const std::string &key)
    {
        while (true)
        {
            RemoteClient *candidate = nullptr;
            {
                PoolLock lock(&pool_mutex);
                std::vector<RemoteClient *> &idle = pool_idle[key];
                if (!idle.empty())
                {
                    candidate = idle.back();
                    idle.pop_back();
                }
            }

            if (candidate == nullptr)
                break;

            // The server may have dropped the session while it was idle.
            if (candidate->IsConnected())
                return candidate;

            candidate->Quit();
            delete candidate;
            PoolLock lock(&pool_mutex);
            pool_key.erase(candidate);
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
            PoolLock lock(&pool_mutex);
            pool_key[client] = key;
        }
        return client;
    }

    void Release(RemoteClient *client, bool healthy)
    {
        if (client == nullptr)
            return;

        std::string key;
        {
            PoolLock lock(&pool_mutex);
            std::map<RemoteClient *, std::string>::iterator it = pool_key.find(client);
            if (it != pool_key.end())
                key = it->second;
        }

        bool pooled = false;
        // An empty key means the pool was cleared while this caller was busy:
        // the connection belongs to a closed session, so close it.
        if (!key.empty() && healthy && client->IsConnected())
        {
            PoolLock lock(&pool_mutex);
            std::vector<RemoteClient *> &idle = pool_idle[key];
            if (idle.size() < POOL_MAX_PER_SITE)
            {
                idle.push_back(client);
                pooled = true;
            }
        }

        if (!pooled)
        {
            client->Quit();
            delete client;
            PoolLock lock(&pool_mutex);
            pool_key.erase(client);
        }

        PoolLock lock(&pool_mutex);
        if (!key.empty() && --pool_checked_out[key] <= 0)
            pool_checked_out.erase(key);
        pthread_cond_broadcast(&pool_cv);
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
            PoolLock lock(&pool_mutex);
            std::vector<RemoteClient *> &idle = pool_idle[key];
            closing.swap(idle);
            pool_idle.erase(key);

            for (size_t i = 0; i < closing.size(); i++)
                pool_key.erase(closing[i]);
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
            PoolLock lock(&pool_mutex);
            idle.swap(pool_idle);
        }

        {
            PoolLock lock(&pool_mutex);
            pool_key.clear();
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