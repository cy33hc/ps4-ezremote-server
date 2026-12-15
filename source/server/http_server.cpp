#include <stdint.h>
#include <string.h>
#include <stddef.h>
#include <string>
#include <pthread.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unistd.h>
#include <json-c/json.h>
#include "http/httplib.h"
#include "server/http_server.h"
#include "server/icon0_png.h"
#include "clients/remote_client.h"
#include "clients/archiveorg.h"
#include "clients/baseclient.h"
#include "clients/ftpclient.h"
#include "clients/gdrive.h"
#include "clients/nfsclient.h"
#include "clients/smbclient.h"
#include "clients/sftpclient.h"
#include "clients/webdav.h"
#include "config.h"
#include "fs.h"
#include "json_object_ref.h"
#include "util.h"

#define SUCCESS_MSG "{ \"result\": { \"success\": true, \"error\": null } }"
#define FAILURE_MSG "{ \"result\": { \"success\": false, \"error\": \"%s\" } }"
#define SUCCESS_MSG_LEN 48
#define MAX_PKG_REQUEST_SIZE 16777216ul
#define MIN(a,b) (((a)<(b))?(a):(b))

// Structure required by sceSystemServiceLaunchApp
typedef struct {
    uint32_t size;
    int32_t userId;
    uint32_t appAttr;
    uint32_t enableCrashReport;
    uint64_t checkFlag;
} LncAppParam;

// Function pointer declaration if not already defined in your SDK headers
extern "C" {
int sceUserServiceInitialize(void* params);
int sceUserServiceTerminate(void);
int sceUserServiceGetForegroundUser(int32_t* userId);
int sceUserServiceGetInitialUser(int32_t* userId);
int sceLncUtilInitialize(void);
int sceLncUtilLaunchApp(const char* titleIdOrUri, const char* argv[], LncAppParam* param);
int sceLncUtilGetAppId(const char* titleid);
}

using namespace httplib;

Server *svr;
int http_server_port = 6701;
static pthread_t bg_download_thread;
static uint64_t g_dl_offset;
// Read by the parallel download worker threads as well, so the flags they
// watch for shutdown and rest-mode pauses are atomic.
static std::atomic<bool> stop_download{false};
static bool stop_server = false;
static std::atomic<bool> in_rest_mode{false};
static pthread_mutex_t download_pause_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t download_pause_cond = PTHREAD_COND_INITIALIZER;
int ezremote_client_port = 8080;

namespace HttpServer
{
    static int FtpCallback(int64_t xfered, void *arg)
    {
        return 1;
    }

    static int DownloadFtpCallback(int64_t xfered, void *arg)
    {
        *g_bytes_transfered = g_dl_offset + xfered;
        return 1;
    }

    std::string dump_headers(const Headers &headers)
    {
        std::string s;
        char buf[BUFSIZ];

        for (auto it = headers.begin(); it != headers.end(); ++it)
        {
            const auto &x = *it;
            snprintf(buf, sizeof(buf), "%s: %s\n", x.first.c_str(), x.second.c_str());
            s += buf;
        }

        return s;
    }

    std::string log(const Request &req, const Response &res)
    {
        std::string s;
        char buf[BUFSIZ];

        s += "================================\n";

        snprintf(buf, sizeof(buf), "%s %s %s", req.method.c_str(),
                 req.version.c_str(), req.path.c_str());
        s += buf;

        std::string query;
        for (auto it = req.params.begin(); it != req.params.end(); ++it)
        {
            const auto &x = *it;
            snprintf(buf, sizeof(buf), "%c%s=%s",
                     (it == req.params.begin()) ? '?' : '&', x.first.c_str(),
                     x.second.c_str());
            query += buf;
        }
        snprintf(buf, sizeof(buf), "%s\n", query.c_str());
        s += buf;

        s += dump_headers(req.headers);

        s += "--------------------------------\n";

        snprintf(buf, sizeof(buf), "%d %s\n", res.status, res.version.c_str());
        s += buf;
        s += dump_headers(res.headers);
        s += "\n";

        if (!res.body.empty())
        {
            s += res.body;
        }

        s += "\n";

        return s;
    }

    void failed(Response &res, int status, const std::string &msg)
    {
        res.status = status;
        char response_msg[msg.length() + strlen(FAILURE_MSG) + 2];
        snprintf(response_msg, sizeof(response_msg), "{ \"result\": { \"success\": false, \"error\": \"%s\" } }", msg.c_str());
        res.set_content(response_msg, strlen(response_msg), "application/json");
        return;
    }

    void bad_request(Response &res, const std::string &msg)
    {
        failed(res, 200, msg);
        return;
    }

    void success(Response &res)
    {
        res.status = 200;
        res.set_content(SUCCESS_MSG, SUCCESS_MSG_LEN, "application/json");
        return;
    }

    static const size_t CLIENT_POOL_MAX_IDLE = 12;

    static std::mutex client_pool_mutex;
    static std::map<std::string, std::vector<RemoteClient *>> client_pool_idle;
    static std::map<RemoteClient *, std::string> client_pool_key;
    static std::map<RemoteClient *, time_t> client_pool_idle_since;

    static std::string ClientPoolKey(const HostInfo &host_info)
    {
        return std::to_string(host_info.type) + "|" + host_info.url + "|" +
               host_info.username + "|" + host_info.password;
    }

    static RemoteClient *CreatePooledClient(const HostInfo &host_info)
    {
        RemoteClient *client = nullptr;

        if (host_info.type == CLIENT_TYPE_SMB)
        {
            client = new SmbClient();
        }
        else if (host_info.type == CLIENT_TYPE_SFTP)
        {
            client = new SFTPClient();
        }
        else if (host_info.type == CLIENT_TYPE_NFS)
        {
            client = new NfsClient();
        }
        else if (host_info.type == CLIENT_TYPE_FTP)
        {
            client = new FtpClient();
        }
        else if (host_info.type == CLIENT_TYPE_WEBDAV)
        {
            client = new WebDAVClient();
        }
        else if (host_info.type == CLIENT_TYPE_GOOGLE)
        {
            client = new GDriveClient();
        }
        else if (host_info.type == CLIENT_TYPE_HTTP_SERVER)
        {
            if (host_info.http_server_type.compare(HTTP_SERVER_ARCHIVEORG) == 0)
            {
                client = new ArchiveOrgClient();
            }
            else
            {
                client = new BaseClient();
            }
        }
        else if (host_info.type == CLIENT_TYPE_FILEHOST)
        {
            client = new BaseClient();
        }

        if (client == nullptr)
        {
            return nullptr;
        }

        if (host_info.type == CLIENT_TYPE_GOOGLE)
        {
            GDriveClient *gclient = (GDriveClient*) client;
            gclient->Connect(host_info.url, host_info.username, host_info.password, host_info.refresh_token);
        }
        else
        {
            client->Connect(host_info.url, host_info.username, host_info.password);
        }

        if (host_info.type == CLIENT_TYPE_HTTP_SERVER &&
            host_info.http_server_type.compare(HTTP_SERVER_GITHUB) == 0)
        {
            BaseClient *base_client = (BaseClient *)client;
            base_client->SetClientPathEncoding(false);
        }

        return client;
    }

    static bool ClientIsConnected(RemoteClient *client)
    {
        return client != nullptr && client->IsConnected();
    }

    static void DestroyPooledClient(RemoteClient *client)
    {
        client->Quit();
        delete client;
    }

    // "reusable" says whether the returned client may be kept in the pool and
    // handed out to another request after it is released. When it is false a
    // fresh connection is created and it is destroyed on release.
    static RemoteClient *AcquireRemoteClient(const HostInfo &host_info, bool reusable)
    {
        const std::string key = ClientPoolKey(host_info);
        std::vector<RemoteClient *> expired;
        RemoteClient *client = nullptr;

        if (reusable)
        {
            std::lock_guard<std::mutex> lock(client_pool_mutex);

            auto idle = client_pool_idle.find(key);
            while (idle != client_pool_idle.end() && !idle->second.empty())
            {
                RemoteClient *candidate = idle->second.back();
                idle->second.pop_back();

                auto idle_since = client_pool_idle_since.find(candidate);
                bool too_old = idle_since != client_pool_idle_since.end() &&
                               (time(NULL) - idle_since->second) > (time_t)candidate->GetMaxIdleTimeout();
                client_pool_idle_since.erase(candidate);

                if (too_old)
                {
                    // The server may have dropped the session while it was
                    // idle. Drop it and try the next one.
                    client_pool_key.erase(candidate);
                    expired.push_back(candidate);
                    continue;
                }

                client = candidate;
                break;
            }
        }

        for (RemoteClient *expired_client : expired)
        {
            DestroyPooledClient(expired_client);
        }

        if (client == nullptr)
        {
            // Connecting can block, so never do it while holding the pool mutex.
            client = CreatePooledClient(host_info);
            if (client == nullptr)
            {
                return nullptr;
            }

            if (reusable)
            {
                std::lock_guard<std::mutex> lock(client_pool_mutex);
                client_pool_key[client] = key;
            }
        }

        return client;
    }

    static void ReleasePooledClient(RemoteClient *client, bool success)
    {
        bool pooled = false;

        {
            std::lock_guard<std::mutex> lock(client_pool_mutex);

            auto key = client_pool_key.find(client);
            if (key != client_pool_key.end() && success && ClientIsConnected(client))
            {
                std::vector<RemoteClient *> &idle = client_pool_idle[key->second];
                if (idle.size() < CLIENT_POOL_MAX_IDLE)
                {
                    client->ResetTransferState();
                    idle.push_back(client);
                    client_pool_idle_since[client] = time(NULL);
                    pooled = true;
                }
            }

            if (!pooled)
            {
                client_pool_key.erase(client);
            }
        }

        if (!pooled)
        {
            DestroyPooledClient(client);
        }
    }

    void ClearClientPool()
    {
        std::vector<RemoteClient *> clients;

        {
            std::lock_guard<std::mutex> lock(client_pool_mutex);

            for (auto &entry : client_pool_idle)
            {
                for (RemoteClient *client : entry.second)
                {
                    clients.push_back(client);
                }
            }

            // Clients still checked out are not destroyed here. Their key is
            // dropped, so they get destroyed when they are released.
            client_pool_idle.clear();
            client_pool_key.clear();
            client_pool_idle_since.clear();
        }

        for (RemoteClient *client : clients)
        {
            DestroyPooledClient(client);
        }
    }

    // Returns a client to the pool. "success" says whether the last operation
    // on it succeeded; a client that failed is never handed out again. Clients
    // that were not acquired as reusable are not in the pool and get destroyed.
    static void ReleaseRemoteClient(RemoteClient *tmp_client, bool success)
    {
        if (tmp_client == nullptr)
        {
            return;
        }

        ReleasePooledClient(tmp_client, success);
    }

    void launch_game_by_title_id(const char* titleId, const int userId)
    {
        sceLncUtilInitialize();
        uint32_t appid = (uint32_t)sceLncUtilGetAppId(titleId);
        if (appid != 0 && (appid & ~0xFFFFFFu) == 0x60000000u)
        {
            return;
        }

        LncAppParam param;
        param.size = sizeof(LncAppParam);
        param.userId = userId; // -1 launches under the current active user
        param.appAttr = 0;
        param.enableCrashReport = 0;
        param.checkFlag = 0;

        sceLncUtilLaunchApp(titleId, NULL, &param);
    }

    // ---- Parallel chunked download ----
    //
    // Ports the parallel downloader from switch-ezremote-client: the file is
    // split into 1 MB chunks and handed out, in order, to the worker threads.
    // Each worker handles exactly one chunk: it downloads it through its own
    // pooled connection, then writes it into the shared "<dest>.tmp" part
    // file through one shared FILE*, strictly in chunk order. The reads and
    // the writes overlap: while one worker holds the part-file lock and
    // writes its chunk, the others are already fetching the next chunks from
    // the network.
    //
    // The thread slots are recycled round-robin: as soon as a worker
    // finishes, a replacement is started into the freed slot, so the number
    // of active workers stays at the configured thread count for the whole
    // run. Every chunk therefore gets a fresh pooled connection instead of
    // one connection being stretched over the entire file.
    //
    // Because the writes happen in order, the part file always grows
    // sequentially and needs no pre-allocation pass: every offset is
    // materialized by the single thread writing it, right before the chunk
    // lands. The resume state is therefore just one counter - the number of
    // chunks fully written - persisted in a "<part>.state" sidecar file.

    struct ParallelJob
    {
        HostInfo host_info;      // workers acquire their own connections from the pool
        const char *src;
        uint64_t total_size;
        uint64_t num_chunks;
        char error[256];         // first failure reason, for the notification
        FILE *file;              // shared part-file handle, opened by the caller
        FILE *state_file;        // shared progress sidecar handle, may be nullptr
        std::mutex state_mutex;  // guards error[] and progress
        uint64_t progress;       // bytes downloaded during this run
    };

    // One recycled worker slot. The worker marks the slot done when it
    // returns; its connection is already back in the pool by then (it is
    // released before the slot-release guard runs), so the replacement
    // thread can pick the connection up again.
    struct ParallelSlot
    {
        ParallelJob *job;
        std::atomic<bool> done;
    };

    // Every block is one range request (or one FTP REST+RETR / SMB read
    // sequence), so small blocks pay that per-request setup far too often.
    // 1 MB matches the largest single write the clients perform and keeps
    // the per-thread buffer small.
    #define PARALLEL_DOWNLOAD_CHUNK_SIZE (1024 * 1024)
    #define PARALLEL_DOWNLOAD_RETRIES 3

    // Serializes access to the shared part/state file handles: all threads
    // write through one FILE each, so seek+write+flush must happen as one
    // atomic step across threads. It also guards the write-order condition
    // variable below.
    static std::mutex parallel_file_mutex;
    static std::condition_variable parallel_write_cv;

    // Chunk hand-out and write-order counters, plus the pipeline stop flag.
    // With in-order writes a chunk that cannot be fetched must not be
    // skipped, so one failed chunk stops the whole run; the next run
    // resumes from it.
    static std::atomic<uint64_t> parallel_next_chunk{0};
    static std::atomic<uint64_t> parallel_next_write{0};
    static std::atomic<bool> parallel_abort{false};

    // Failure reason of the last parallel download; surfaced by the
    // download thread's failure notification.
    static char parallel_error[256];

    static void ParallelJobError(ParallelJob *job, const char *fmt, ...)
    {
        std::lock_guard<std::mutex> lock(job->state_mutex);
        if (job->error[0] == '\0')
        {
            va_list args;
            va_start(args, fmt);
            vsnprintf(job->error, sizeof(job->error), fmt, args);
            va_end(args);
        }
    }

    // Stops the pipeline and wakes every thread waiting for its write turn.
    static void ParallelStop()
    {
        parallel_abort = true;
        parallel_file_mutex.lock();
        parallel_write_cv.notify_all();
        parallel_file_mutex.unlock();
    }

    static void ParallelProgressAdd(ParallelJob *job, uint64_t bytes)
    {
        std::lock_guard<std::mutex> lock(job->state_mutex);
        job->progress += bytes;
    }

    static void *ParallelChunkThread(void *argp)
    {
        ParallelSlot *slot = (ParallelSlot *)argp;
        ParallelJob *job = slot->job;

        // Declared before the client is released so it is destroyed last:
        // the connection returns to the pool first, and only then is the
        // slot marked free for its round-robin replacement.
        struct SlotRelease
        {
            ParallelSlot *slot;
            ~SlotRelease() { slot->done.store(true); }
        } slot_release{slot};

        // Each chunk is fetched through its own pooled connection. A failed
        // acquire means the site is unreachable, which no replacement thread
        // can work around either, so the run stops instead of cycling.
        RemoteClient *client = AcquireRemoteClient(job->host_info, true);
        if (client == nullptr)
        {
            ParallelJobError(job, "no connection available for a worker");
            ParallelStop();
            return nullptr;
        }

        bool client_ok = false;
        char *buffer = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
        if (buffer == nullptr)
        {
            ParallelJobError(job, "worker out of memory");
            ParallelStop();
            ReleaseRemoteClient(client, false);
            return nullptr;
        }

        // One chunk per worker: the orchestrator starts a replacement as
        // soon as this thread returns. Chunks are handed out in order, so
        // the write order matches the file order and the part file grows
        // sequentially.
        uint64_t index = parallel_next_chunk.fetch_add(1);
        if (index < job->num_chunks)
        {
            const uint64_t chunk_size = PARALLEL_DOWNLOAD_CHUNK_SIZE;
            uint64_t offset = index * chunk_size;
            uint64_t to_read = MIN(chunk_size, job->total_size - offset);
            int attempts = PARALLEL_DOWNLOAD_RETRIES + 1;

            // Fetch the chunk with no lock held: this is what overlaps with
            // the other workers writing the chunks ahead of this one.
            bool downloaded = false;
            for (int attempt = 0; attempt < attempts; attempt++)
            {
                if (stop_download || in_rest_mode || parallel_abort)
                    break;

                // The range request streams into this worker's chunk buffer.
                uint64_t got = 0;
                httplib::DataSink sink;
                sink.write = [&buffer, &got, to_read](const char *data, size_t len) -> bool
                {
                    if (got + len > to_read)
                        return false;
                    memcpy(buffer + got, data, len);
                    got += len;
                    return true;
                };

                if (client->GetRange(job->src, sink, to_read, offset) == 1)
                {
                    downloaded = true;
                    break;
                }

                ParallelJobError(job, "chunk %llu at %llu: %s",
                                 (unsigned long long)index, (unsigned long long)offset, client->LastResponse());
                if (attempt + 1 < attempts)
                    usleep(1000 * 1000);
            }

            if (!downloaded)
            {
                ParallelStop(); // in-order writes: a missing chunk cannot be skipped
            }
            else
            {
                client_ok = true;
                ParallelProgressAdd(job, to_read);

                // Write the chunk once every preceding chunk is on disk.
                // While this worker waits for its turn, the others are
                // downloading the chunks behind it. The timed wait lets a
                // stop or a rest-mode pause be noticed even though those
                // are not signalled on the condition variable.
                {
                    std::unique_lock<std::mutex> lk(parallel_file_mutex);
                    while (parallel_next_write.load() < index && !parallel_abort &&
                           !stop_download && !in_rest_mode)
                        parallel_write_cv.wait_for(lk, std::chrono::milliseconds(250));

                    if (!parallel_abort && !stop_download && !in_rest_mode &&
                        parallel_next_write.load() >= index)
                    {
                        int wrote = (FS::Seek(job->file, offset) == 0)
                                        ? FS::Write(job->file, buffer, (uint32_t)to_read)
                                        : -1;
                        if (wrote != (int)to_read)
                        {
                            ParallelJobError(job, "chunk %llu at %llu: write failed: %s",
                                             (unsigned long long)index, (unsigned long long)offset, strerror(errno));
                            parallel_abort = true;
                            parallel_write_cv.notify_all();
                        }
                        else
                        {
                            fflush(job->file);

                            // Optional progress sidecar. When it is
                            // unavailable the download still runs, it just
                            // cannot resume across runs.
                            if (job->state_file != nullptr)
                            {
                                uint64_t completed = index + 1;
                                FS::Seek(job->state_file, 0);
                                FS::Write(job->state_file, &completed, sizeof(completed));
                                fflush(job->state_file);
                            }

                            parallel_next_write.store(index + 1);
                            parallel_write_cv.notify_all();
                        }
                    }
                }
            }
        }
        else
        {
            // No chunks left: the connection was never used, keep it.
            client_ok = true;
        }

        free(buffer);
        ReleaseRemoteClient(client, client_ok);
        return nullptr;
    }

    // Downloads one queued item as parallel chunks into the "<temp_file>"
    // part file. Returns 1 when the file is complete and has been moved to
    // dest_path, 0 otherwise. On 0 the part file and its state sidecar are
    // kept so the next run can resume from the first chunk that is missing;
    // parallel_error holds the failure reason then.
    static int DownloadFileParallel(BgDownloadData &item, const char *temp_file)
    {
        std::string part = temp_file;
        std::string state = part + ".state";
        parallel_error[0] = '\0';

        int num_threads = parallel_download_threads;
        if (num_threads < 1)
            num_threads = 1;
        if (num_threads > MAX_PARALLEL_DOWNLOAD_THREADS)
            num_threads = MAX_PARALLEL_DOWNLOAD_THREADS;

        const uint64_t chunk_size = PARALLEL_DOWNLOAD_CHUNK_SIZE;
        uint64_t total_size = item.file_size;
        uint64_t num_chunks = (total_size + chunk_size - 1) / chunk_size;

        FS::MkDirs(item.dest_path, true);

        // Resume when a previous parallel run left a valid state file and a
        // part file holding exactly the chunks it reports. The writes are in
        // order, so the part file always contains chunks 0..completed-1 and
        // its size doubles as the resume check - the file is never
        // pre-allocated to the full size up front. A temp file left behind
        // by a single-stream run has no state to validate against and is
        // discarded, restarting the download.
        uint64_t start_chunk = 0;
        bool resume = false;
        if (FS::GetSize(state) == (int64_t)sizeof(uint64_t))
        {
            FILE *f = FS::OpenRead(state);
            if (f != nullptr)
            {
                uint64_t completed = 0;
                if (FS::Read(f, &completed, sizeof(completed)) == (int)sizeof(completed) &&
                    completed <= num_chunks &&
                    FS::GetSize(part) == (int64_t)MIN(completed * chunk_size, total_size))
                {
                    resume = true;
                    start_chunk = completed;
                }
                FS::Close(f);
            }
        }

        FILE *part_file = nullptr;
        if (resume)
        {
            part_file = FS::OpenRW(part);
            if (part_file == nullptr)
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
            // chunk by chunk as the workers write to it, in order.
            part_file = FS::Create(part);
            if (part_file == nullptr)
            {
                snprintf(parallel_error, sizeof(parallel_error), "cannot create part file: %s", strerror(errno));
                return 0;
            }

            // Write the zeroed state file.
            FILE *f = FS::Create(state);
            if (f != nullptr)
            {
                uint64_t zero = 0;
                FS::Write(f, &zero, sizeof(zero));
                fflush(f);
                FS::Close(f);
            }
        }

        FILE *state_file = FS::OpenRW(state);

        uint64_t already = MIN(start_chunk * chunk_size, total_size);
        item.bytes_transfered = already;

        parallel_next_chunk = start_chunk;
        parallel_next_write = start_chunk;
        parallel_abort = false;

        ParallelJob job;
        job.host_info = item.host_info;
        job.src = item.src_path.c_str();
        job.total_size = total_size;
        job.num_chunks = num_chunks;
        job.error[0] = '\0';
        job.file = part_file;
        job.state_file = state_file;
        job.progress = 0;

        ParallelSlot slots[MAX_PARALLEL_DOWNLOAD_THREADS];
        for (int i = 0; i < MAX_PARALLEL_DOWNLOAD_THREADS; i++)
            slots[(size_t)i].job = &job;

        // Round-robin slot recycling: 0 = free, 1 = running, 2 = unusable
        // (create failed, never retried). As soon as a worker marks its
        // slot done it is reaped and offered to the next spawn, so the
        // number of active workers stays at num_threads while chunks remain.
        pthread_t thread_ids[MAX_PARALLEL_DOWNLOAD_THREADS];
        unsigned char slot_state[MAX_PARALLEL_DOWNLOAD_THREADS] = {0};
        uint64_t next_slot = 0;
        int live = 0;

        while (true)
        {
            while (live < num_threads && parallel_next_chunk.load() < job.num_chunks &&
                   !parallel_abort && !stop_download && !in_rest_mode)
            {
                int slot = -1;
                for (int k = 0; k < num_threads; k++)
                {
                    int cand = (int)((next_slot + (uint64_t)k) % (uint64_t)num_threads);
                    if (slot_state[(size_t)cand] == 0)
                    {
                        slot = cand;
                        next_slot = (uint64_t)cand + 1;
                        break;
                    }
                }
                if (slot < 0)
                    break;

                slots[(size_t)slot].done.store(false);
                if (pthread_create(&thread_ids[(size_t)slot], NULL, ParallelChunkThread, &slots[(size_t)slot]) != 0)
                {
                    slot_state[(size_t)slot] = 2;
                    continue;
                }
                slot_state[(size_t)slot] = 1;
                live++;
            }

            if (live == 0)
                break;

            // Publish the progress for the web UI while the workers run.
            {
                std::lock_guard<std::mutex> lock(job.state_mutex);
                item.bytes_transfered = MIN(already + job.progress, total_size);
            }

            // Reap the workers that finished so their slots can be reused.
            for (int k = 0; k < num_threads; k++)
            {
                if (slot_state[(size_t)k] == 1 && slots[(size_t)k].done.load())
                {
                    pthread_join(thread_ids[(size_t)k], NULL);
                    slot_state[(size_t)k] = 0;
                    live--;
                }
            }

            usleep(5 * 1000); // 5 ms
        }

        FS::Close(part_file);
        if (state_file != nullptr)
            FS::Close(state_file);

        bool all_done = (parallel_next_write.load() == num_chunks) && !stop_download && !in_rest_mode;

        if (all_done)
        {
            int ret = FS::Move(part, item.dest_path) ? 1 : 0;
            if (ret)
                FS::Rm(state);
            item.bytes_transfered = total_size;
            return ret;
        }

        // Keep the part file and state file so the next run can resume from
        // the first chunk that is missing.
        {
            std::lock_guard<std::mutex> lock(job.state_mutex);
            item.bytes_transfered = MIN(already + job.progress, total_size);
            if (job.error[0] != '\0')
                snprintf(parallel_error, sizeof(parallel_error), "%s", job.error);
        }
        return 0;
    }

    // Runs the parallel chunked download with thread cancellation deferred:
    // the worker threads reference this call's stack until they observe the
    // stop flags, so a shutdown cancel must not tear it down underneath
    // them. The run winds down on its own once stop_download is set.
    static int RunParallelDownload(BgDownloadData &item, const char *temp_file)
    {
        int old_cancel_state;
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel_state);
        int ret = DownloadFileParallel(item, temp_file);
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &old_cancel_state);
        return ret;
    }

    void *DownloadFilesThread(void *argp)
    {
        char temp_file[2049];
        uint64_t tmp_file_size;
        int ret;

        while (!stop_download)
        {
            // Wait while paused (e.g. during rest mode)
            pthread_mutex_lock(&download_pause_mutex);
            while (in_rest_mode && !stop_download)
            {
                pthread_cond_wait(&download_pause_cond, &download_pause_mutex);
            }
            pthread_mutex_unlock(&download_pause_mutex);

            if (stop_download)
                break;

            // Apply history clears from the previous pass.
            bool removed_any = false;
            for (std::deque<BgDownloadData>::iterator it = bg_download_list.begin(); it != bg_download_list.end();)
            {
                if (it->remove_requested)
                {
                    it = bg_download_list.erase(it);
                    removed_any = true;
                }
                else
                {
                    ++it;
                }
            }
            if (removed_any)
                CONFIG::SaveBgDownloadData();

            for (int i=0; i < bg_download_list.size(); i++)
            {
                if (bg_download_list[i].state == STATE_PENDING)
                {
                    // With parallel downloads enabled and a known file size,
                    // the chunked downloader fetches the file over several
                    // pooled connections. Otherwise the pool hands a client
                    // out exclusively, so the download owns its connection
                    // for the whole file and returns it to the pool when it
                    // is done.
                    bool used_parallel = (parallel_download_threads > 1 && bg_download_list[i].file_size > 0);
                    RemoteClient *tmp_client = nullptr;

                    if (!used_parallel)
                    {
                        tmp_client = AcquireRemoteClient(bg_download_list[i].host_info, true);
                        if (tmp_client == nullptr)
                        {
                            continue;;
                        }

                        g_bytes_transfered = &(bg_download_list[i].bytes_transfered);
                        if (bg_download_list[i].host_info.type == CLIENT_TYPE_FTP)
                        {

                            FtpClient *ftpclient = (FtpClient*)tmp_client;
                            g_dl_offset = 0;
                            ftpclient->SetCallbackBytes(1);
                            ftpclient->SetCallbackXferFunction(DownloadFtpCallback);
                        }
                    }

                    bg_download_list[i].state = STATE_DOWNLOADING;
                    CONFIG::SaveBgDownloadData();

                    snprintf(temp_file, sizeof(temp_file), "%s.tmp", bg_download_list[i].dest_path.c_str());
                    Util::Notify("Started download %s", bg_download_list[i].dest_path.c_str());

                    if (used_parallel)
                    {
                        ret = RunParallelDownload(bg_download_list[i], temp_file);
                    }
                    else
                    {
                        ret = tmp_client->Get(temp_file, bg_download_list[i].src_path);
                    }

                    if (ret == 0)
                    {
                        // A shutdown is not a failure: keep the item in a
                        // resumable state so the next start continues where
                        // this one stopped, like the rest-mode pause above.
                        if (!in_rest_mode && !stop_download)
                        {
                            bg_download_list[i].state = STATE_FAILED;
                            if (used_parallel && parallel_error[0] != '\0')
                                Util::Notify("Failed to download %s - %s", bg_download_list[i].dest_path.c_str(), parallel_error);
                            else
                                Util::Notify("Failed to download %s", bg_download_list[i].dest_path.c_str());
                        }
                        if (tmp_client != nullptr)
                            ReleaseRemoteClient(tmp_client, false);
                        sleep(5);
                        break;
                    }
                    else
                    {
                        // The parallel downloader has already moved the
                        // part file into place; the single-stream download
                        // leaves it for the rename here.
                        if (!used_parallel)
                            FS::Rename(temp_file, bg_download_list[i].dest_path);
                        Util::Notify("Completed download %s", bg_download_list[i].dest_path.c_str());
                        bg_download_list[i].state = STATE_SUCCESS;
                    }
                    CONFIG::SaveBgDownloadData();

                    if (tmp_client != nullptr)
                        ReleaseRemoteClient(tmp_client, true);
                }
                else if (bg_download_list[i].state == STATE_DOWNLOADING || (bg_download_list[i].state == STATE_FAILED && bg_download_list[i].failed_attempts < 5))
                {
                    // Resume interrupted download
                    bool used_parallel = (parallel_download_threads > 1 && bg_download_list[i].file_size > 0);
                    RemoteClient *tmp_client = nullptr;

                    if (!used_parallel)
                    {
                        // The pool hands a client out exclusively, so the download
                        // owns its connection for the whole file and returns it to
                        // the pool when it is done.
                        tmp_client = AcquireRemoteClient(bg_download_list[i].host_info, true);
                        if (tmp_client == nullptr)
                        {
                            continue;
                        }

                        g_bytes_transfered = &(bg_download_list[i].bytes_transfered);
                        if (bg_download_list[i].host_info.type == CLIENT_TYPE_FTP)
                        {

                            FtpClient *ftpclient = (FtpClient*)tmp_client;
                            ftpclient->SetCallbackBytes(1);
                            ftpclient->SetCallbackXferFunction(DownloadFtpCallback);
                        }
                    }

                    bg_download_list[i].state = STATE_RESUMED;

                    snprintf(temp_file, sizeof(temp_file), "%s.tmp", bg_download_list[i].dest_path.c_str());
                    // Check if temp file still exists, if exists then resume download
                    Util::Notify("Resuming download %s", bg_download_list[i].dest_path.c_str());

                    if (used_parallel)
                    {
                        // The parallel downloader resumes from its state
                        // sidecar and reports progress through it.
                        ret = RunParallelDownload(bg_download_list[i], temp_file);
                    }
                    else if (FS::FileExists(temp_file))
                    {
                        tmp_file_size = FS::GetSize(temp_file);
                        g_dl_offset = tmp_file_size;
                        ret = tmp_client->Get(temp_file, bg_download_list[i].src_path, tmp_file_size);
                    }
                    else
                    {
                        g_dl_offset = 0;
                        ret = tmp_client->Get(temp_file, bg_download_list[i].src_path);
                    }

                    if (ret == 0)
                    {
                        // A shutdown is not a failure: keep the item in a
                        // resumable state so the next start continues where
                        // this one stopped, without burning an attempt.
                        if (!in_rest_mode && !stop_download)
                        {
                            bg_download_list[i].state = STATE_FAILED;
                            bg_download_list[i].failed_attempts++;
                            if (used_parallel && parallel_error[0] != '\0')
                                Util::Notify("Failed to download %s. Attempt %d - %s", bg_download_list[i].dest_path.c_str(), bg_download_list[i].failed_attempts, parallel_error);
                            else
                                Util::Notify("Failed to download %s. Attempt %d", bg_download_list[i].dest_path.c_str(), bg_download_list[i].failed_attempts);
                            if (bg_download_list[i].failed_attempts >= 5)
                            {
                                CONFIG::SaveBgDownloadData();
                            }
                        }
                        if (tmp_client != nullptr)
                            ReleaseRemoteClient(tmp_client, false);
                        sleep(bg_download_list[i].failed_attempts * 5);
                        break;
                    }
                    else
                    {
                        if (!used_parallel)
                            FS::Rename(temp_file, bg_download_list[i].dest_path);
                        Util::Notify("Completed download %s", bg_download_list[i].dest_path.c_str());
                        bg_download_list[i].state = STATE_SUCCESS;
                    }
                    CONFIG::SaveBgDownloadData();

                    if (tmp_client != nullptr)
                        ReleaseRemoteClient(tmp_client, true);
                }
            }

            sleep(1);
        }

        return nullptr;
    }

    void *ServerThread(void *argp)
    {
        svr->Get("/", [&](const Request &req, Response &res)
        {
            res.set_redirect("/index.html");
        });

        svr->Post("/store_bg_install_data", [&](const Request &req, Response &res)
        {
            json_object *jobj = json_tokener_parse(req.body.c_str());
            JsonObjectRef jobj_ref(jobj);
            if (jobj != nullptr)
            {
                PackageInstallData pkg_data;
                std::string hash = JsonGetString(jobj, "hash");
                pkg_data.host_info.url = JsonGetString(jobj, "url");
                pkg_data.host_info.username = JsonGetString(jobj, "username");
                pkg_data.host_info.password = JsonGetString(jobj, "password");
                pkg_data.host_info.refresh_token = JsonGetString(jobj, "refresh_token");
                pkg_data.path = JsonGetString(jobj, "path");
                pkg_data.host_info.http_server_type = JsonGetString(jobj, "http_server_type");
                pkg_data.timestamp = Util::GetTick();
                pkg_data.host_info.type = json_object_get_int(json_object_object_get(jobj, "type"));
                pkg_data.size = json_object_get_uint64(json_object_object_get(jobj, "file_size"));

                if (pkg_data.host_info.url.empty() || hash.empty())
                {
                    bad_request(res, "Required url_param or hash parameter missing");
                    return;
                }

                CONFIG::AddPackageInstallHostData(hash, pkg_data);
                CONFIG::SavePackageInstallHostData();
            }
        });

        svr->Get("/bg_install/(.*)", [&](const Request &req, Response &res)
        {
            std::string hash = req.matches[1];
            // Holds a reference to the entry for the whole request, so a
            // concurrent /store_bg_install_data cannot free it under us.
            std::shared_ptr<PackageInstallData> pkg_host_data = CONFIG::GetPackageInstallHostData(hash);
            RemoteClient *tmp_client;

            if (pkg_host_data == nullptr)
            {
                failed(res, 500, "Cannot resume background install of " + hash + ". Host data not found.");
                return;
            }

            tmp_client = AcquireRemoteClient(pkg_host_data->host_info, true);
            if (tmp_client == nullptr)
            {
                res.status = 500;
                return;
            }

            std::string path = pkg_host_data->path;

            if (req.ranges.empty())
            {
                res.status = 200;

                res.set_content_provider(
                    pkg_host_data->size, "application/octet-stream",
                    [tmp_client, path](size_t offset, size_t length, DataSink &sink) {
                        // On pkg initial request, the PS4 doesn't really need to get the full content of the pkg,
                        // probably just to get the content length or check if pkg exists so just return the first 128kb
                        int ret = tmp_client->GetRange(path, sink, (1024*128), offset);
                        return (ret == 1);
                    },
                    [tmp_client, path](bool success) {
                        ReleaseRemoteClient(tmp_client, success);
                    });
            }
            else
            {
                res.status = 206;
                res.set_content_provider(
                    pkg_host_data->size, "application/octet-stream",
                    [tmp_client, path](size_t offset, size_t length, DataSink &sink) {
                        int ret;
                        // On some pkg request, it range it from xxx-pkg_size which can be in several GBS.
                        // Only return the MAX_PKG_REQUEST_SIZE of 16MB
                        size_t read_length = MIN(length, MAX_PKG_REQUEST_SIZE);
                        ret = tmp_client->GetRange(path, sink, read_length, offset);
                        return (ret==1);
                    },
                    [tmp_client, path](bool success) {
                        ReleaseRemoteClient(tmp_client, success);
                    });
            }
        });

        svr->Post("/download_url", [&](const Request &req, Response &res)
        {
            json_object *jobj = json_tokener_parse(req.body.c_str());
            if (jobj != nullptr)
            {
                JsonObjectRef jobj_ref(jobj);

                BgDownloadData download_data;
                download_data.host_info.type = json_object_get_int(json_object_object_get(jobj, "type"));
                download_data.host_info.url = JsonGetString(jobj, "url");
                download_data.host_info.username = JsonGetString(jobj, "username");
                download_data.host_info.password = JsonGetString(jobj, "password");
                download_data.host_info.refresh_token = JsonGetString(jobj, "refresh_token");
                download_data.host_info.http_server_type = JsonGetString(jobj, "http_server_type");
                download_data.src_path = JsonGetString(jobj, "src_path");
                download_data.dest_path = JsonGetString(jobj, "dest_path");
                download_data.file_size = json_object_get_uint64(json_object_object_get(jobj, "size"));
                download_data.state = STATE_PENDING;
                download_data.id = json_object_get_uint64(json_object_object_get(jobj, "id"));
                download_data.bytes_transfered = 0;
                download_data.timestamp = Util::GetTick();
                download_data.failed_attempts = 0;

                if (download_data.host_info.url.empty() || download_data.src_path.empty() || download_data.dest_path.empty())
                {
                    bad_request(res, "Required parameters are missing");
                    return;
                }

                CONFIG::AddBgDownloadData(download_data);
                CONFIG::SaveBgDownloadData();
            }
        });

        svr->Get("/get_download_state", [&](const Request &req, Response &res)
        {
            json_object *download_list = json_object_new_array();
            JsonObjectRef jobj_ref(download_list);

            for (int i=0; i < bg_download_list.size(); i++)
            {
                // Cleared rows stay in the deque until the download thread's next
                // pass; hide them immediately here.
                if (bg_download_list[i].remove_requested)
                    continue;

                json_object *download_item_obj = json_object_new_object();
                json_object_object_add(download_item_obj, "path", json_object_new_string(bg_download_list[i].dest_path.c_str()));
                json_object_object_add(download_item_obj, "bytes_transfered", json_object_new_uint64(bg_download_list[i].bytes_transfered));
                json_object_object_add(download_item_obj, "file_size", json_object_new_uint64(bg_download_list[i].file_size));
                json_object_object_add(download_item_obj, "state", json_object_new_int(bg_download_list[i].state));
                json_object_object_add(download_item_obj, "timestamp", json_object_new_uint64(bg_download_list[i].timestamp/1000000));
                json_object_array_add(download_list, download_item_obj);
            }
            
            const char *payload_str = json_object_to_json_string(download_list);

            res.status = 200;
            res.set_content(payload_str, "application/json");
        });

        svr->Post("/clear_download_history", [&](const Request &req, Response &res)
        {
            int removed = 0;
            for (size_t i = 0; i < bg_download_list.size(); i++)
            {
                BgDownloadData &item = bg_download_list[i];
                if (item.state == STATE_SUCCESS || (item.state == STATE_FAILED && item.failed_attempts >= 5))
                {
                    item.remove_requested = true;
                    removed++;
                }
            }

            json_object *result = json_object_new_object();
            JsonObjectRef result_ref(result);
            json_object_object_add(result, "removed", json_object_new_int(removed));
            const char *payload = json_object_to_json_string(result);
            res.status = 200;
            res.set_content(payload, "application/json");
        });
 
        svr->Get("/start_client.html", [&](const Request & /*req*/, Response &res)
        {
            char version[20];
            sprintf(version, "%.2f", EZREMOTE_VERSION);

            std::string page = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>ezRemote Client</title>
<style>
  :root {
    --bg: #1b1b1c;
    --panel: #252526;
    --panel-alt: #2d2d30;
    --line: #3f3f46;
    --text: #e4e4e4;
    --muted: #979797;
    --accent: #1d97ec;
    --accent-deep: #0077c8;
    --mint: #57a64a;
    --rose: #f14c4c;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    min-height: 100dvh;
    display: grid;
    place-items: center;
    padding: 24px;
    background:
      radial-gradient(900px 500px at 50% -10%, rgba(29, 151, 236, 0.18), transparent 70%),
      var(--bg);
    color: var(--text);
    font-family: ui-sans-serif, system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
  }
  .card {
    width: 100%;
    max-width: 460px;
    border: 1px solid var(--line);
    border-radius: 20px;
    background: linear-gradient(180deg, var(--panel-alt), var(--panel) 40%);
    box-shadow: 0 24px 60px rgba(0, 0, 0, 0.55), inset 0 1px 0 rgba(255, 255, 255, 0.04);
    padding: 36px 32px 32px;
    text-align: center;
  }
  .logo {
    width: 112px;
    height: 112px;
    margin: 0 auto 22px;
    display: block;
    border-radius: 24px;
    box-shadow: 0 12px 30px rgba(0, 0, 0, 0.5);
    background: var(--panel-alt);
    object-fit: cover;
  }
  .logo.fallback {
    display: grid;
    place-items: center;
    border: 1px solid var(--line);
    color: var(--accent);
    font-size: 44px;
    font-weight: 700;
  }
  h1 {
    margin: 0;
    font-size: 1.65rem;
    font-weight: 650;
    letter-spacing: -0.02em;
  }
  .subtitle {
    margin: 8px 0 0;
    font-size: 0.9rem;
    color: var(--muted);
  }
  .status {
    margin: 22px 0 0;
    display: flex;
    align-items: center;
    justify-content: center;
    gap: 8px;
    font-size: 0.82rem;
    color: var(--muted);
    min-height: 20px;
  }
  .dot {
    width: 8px;
    height: 8px;
    border-radius: 50%;
    background: var(--muted);
    transition: background 200ms ease;
  }
  .dot.on { background: var(--mint); box-shadow: 0 0 10px rgba(87, 166, 74, 0.7); }
  .dot.off { background: var(--rose); box-shadow: 0 0 10px rgba(241, 76, 76, 0.6); }
  .launch {
    margin-top: 26px;
    width: 100%;
    display: inline-flex;
    align-items: center;
    justify-content: center;
    gap: 10px;
    padding: 14px 18px;
    border: 1px solid rgba(29, 151, 236, 0.45);
    border-radius: 12px;
    background: linear-gradient(180deg, var(--accent), var(--accent-deep));
    color: #fff;
    font-size: 1rem;
    font-weight: 650;
    text-decoration: none;
    cursor: pointer;
    transition: filter 150ms ease, transform 150ms ease;
  }
  .launch:hover { filter: brightness(1.1); }
  .launch:active { transform: translateY(1px); }
  .launch[aria-disabled="true"] { opacity: 0.55; pointer-events: none; }
  .hint {
    margin: 18px 0 0;
    font-size: 0.75rem;
    color: var(--muted);
    line-height: 1.6;
  }
  .spinner {
    width: 16px;
    height: 16px;
    border-radius: 50%;
    border: 2px solid rgba(255, 255, 255, 0.35);
    border-top-color: #fff;
    animation: spin 700ms linear infinite;
  }
  @keyframes spin { to { transform: rotate(360deg); } }
</style>
</head>
<body>
  <main class="card">
    <img class="logo" src="/icon0.png" alt="ezRemote Client" onerror="this.classList.add('fallback');this.outerHTML='<div class=&quot;logo fallback&quot;>ez</div>';">
    <h1>ezRemote Client</h1>
    <p class="subtitle">ezRemote Server v{{VERSION}}</p>

    <div class="status">
      <span class="dot" id="dot"></span>
      <span id="status">Checking whether the client is running…</span>
    </div>

    <a class="launch" id="launch" href="/start_client">
      <span id="launch-label">Launch ezRemote Client</span>
    </a>

    <p class="hint">
      Starts ezRemote Client through the loader and opens its web UI.<br>
      If it is already running, you are taken straight to it.
    </p>
  </main>

  <script>
    const launch = document.getElementById("launch");
    const label = document.getElementById("launch-label");
    const dot = document.getElementById("dot");
    const status = document.getElementById("status");

    async function probe() {
      try {
        const response = await fetch(`//${location.hostname}:{{CLIENT_PORT}}/version`, { cache: "no-store" });
        const running = response.ok;
        dot.className = "dot " + (running ? "on" : "off");
        status.textContent = running ? "Client is running" : "Client is not running";
      } catch {
        dot.className = "dot off";
        status.textContent = "Client is not running";
      }
    }

    launch.addEventListener("click", () => {
      launch.setAttribute("aria-disabled", "true");
      label.innerHTML = '<span class="spinner"></span> Starting…';
      status.textContent = "Launching the client, this can take a few seconds";
    });

    probe();
    setInterval(probe, 5000);
  </script>
</body>
</html>)HTML";

            const char *marker = "{{VERSION}}";
            size_t pos = page.find(marker);
            if (pos != std::string::npos)
                page.replace(pos, strlen(marker), version);

            // The launch page probes the client's web UI directly, so it needs
            // the port the client is currently configured on rather than the
            // default baked into the template.
            const char *port_marker = "{{CLIENT_PORT}}";
            std::string port = std::to_string(ezremote_client_port);
            size_t port_pos = page.find(port_marker);
            if (port_pos != std::string::npos)
                page.replace(port_pos, strlen(port_marker), port);

            res.status = 200;
            res.set_header("Cache-Control", "no-store");
            res.set_content(page, "text/html");
        });

        svr->Post("/set_headless_mode", [&](const Request &req, Response &res)
        {
            bool enabled = false;
            json_object *jobj = json_tokener_parse(req.body.c_str());
            if (jobj != nullptr)
            {
                json_object *value = json_object_object_get(jobj, "headless_mode");
                if (value == nullptr)
                    value = json_object_object_get(jobj, "headlessMode");
                if (value != nullptr)
                    enabled = json_object_get_boolean(value) != 0;
                else if (json_object_is_type(jobj, json_type_boolean))
                    enabled = json_object_get_boolean(jobj) != 0;
                else if (json_object_is_type(jobj, json_type_int))
                    enabled = json_object_get_int(jobj) != 0;
                else if (json_object_is_type(jobj, json_type_string))
                {
                    const char *text = json_object_get_string(jobj);
                    enabled = text != nullptr && (strcmp(text, "1") == 0 || strcasecmp(text, "true") == 0);
                }
                json_object_put(jobj);
            }
            else
            {
                enabled = req.body == "1" || req.body == "true";
            }

            // Memory only: the client persists config.ini.
            headless_mode = enabled;
            res.status = 200;
            res.set_content(enabled ? "1" : "0", "text/plain");
        });

        svr->Get("/start_client", [&](const Request &req, Response &res)
        {
            bool started = false;
            int32_t userId = -1;
            sceUserServiceInitialize(NULL);
            if (sceUserServiceGetForegroundUser(&userId) < 0 || userId <= 0) {
                res.status = 200;
                res.set_content("<html><body><p>Cannot start ezRemote Client. User needs to be signed in on the PS4.</p></body></html>", "text/html");
                return;
            }

            launch_game_by_title_id(headless_mode ? EZREMOTE_HEADLESS_CLIENT_TITLE_ID : EZREMOTE_CLIENT_TITLE_ID, userId);

            for (int attempt = 0; attempt < 15 && !started; attempt++)
            {
                sleep(1);

                httplib::Client check("127.0.0.1", ezremote_client_port);
                check.set_connection_timeout(1, 0);
                check.set_read_timeout(1, 0);
                auto result = check.Get("/version");
                if (result && result->status == 200)
                {
                    started = true;
                    break;
                }
            }

            if (!started)
            {
                res.status = 200;
                res.set_content("<html><body><p>ezRemote Client did not start. Check that the loader is running.</p></body></html>", "text/html");
                return;
            }

            // The console the browser reached us on, on the client's own port.
            std::string host = req.get_header_value("Host");
            size_t colon = host.find(':');
            if (colon != std::string::npos)
                host = host.substr(0, colon);
            if (host.empty())
                host = "127.0.0.1";

            res.set_redirect("http://" + host + ":" + std::to_string(ezremote_client_port) + "/index.html");
        });

        svr->Post("/change_ezremote_client_port", [&](const Request & req, Response &res)
        {
            ezremote_client_port = std::stoi(req.body);
            res.status = 200;
        });

        svr->Get("/icon0.png", [&](const Request & /*req*/, Response &res)
        {
            res.set_header("Cache-Control", "public, max-age=31536000, immutable");
            res.set_content(reinterpret_cast<const char *>(icon0_png), icon0_png_len, "image/png");
        });

        svr->Get("/stop", [&](const Request & /*req*/, Response & /*res*/)
        {
            stop_server = true;
            svr->stop();
        });

        svr->Get("/version", [&](const Request & req, Response &res)
        {
            res.status = 200;
            char version[20];
            sprintf(version, "%.2f", EZREMOTE_VERSION);
            res.set_content(version, "text/html");
        });

        svr->set_error_handler([](const Request & /*req*/, Response &res)
        {
            const char *fmt = "<p>Error Status: <span style='color:red;'>%d</span></p>";
            char buf[BUFSIZ];
            snprintf(buf, sizeof(buf), fmt, res.status);
            res.set_content(buf, "text/html");
        });

        /*
        svr->set_logger([](const Request &req, const Response &res)
        {
            dbglogger_log("%s", log(req, res).c_str());
        });
        */
       
        svr->set_payload_max_length(1024 * 1024 * 12);
        svr->set_tcp_nodelay(true);
        svr->set_mount_point("/", "/");

        svr->listen("0.0.0.0", http_server_port);

        return NULL;
    }

    void PauseDownloadThread()
    {
        pthread_mutex_lock(&download_pause_mutex);
        in_rest_mode = true;
        pthread_mutex_unlock(&download_pause_mutex);
    }

    void ResumeDownloadThread()
    {
        pthread_mutex_lock(&download_pause_mutex);
        in_rest_mode = false;
        pthread_cond_signal(&download_pause_cond);
        pthread_mutex_unlock(&download_pause_mutex);
    }

    void Start()
    {
        if (svr == nullptr)
            svr = new Server();
        if (!svr->is_valid())
        {
            return;
        }
        
        while (!stop_server)
        {
            if (!in_rest_mode)
            {
                Util::Notify("Starting ezRemote Server %.2f on port %d", EZREMOTE_VERSION, http_server_port);
                ServerThread(nullptr);
            }

            if (!stop_server && !in_rest_mode)
            {
                sleep(3);
                delete svr;
                svr = new Server();
            }
        }
    }

    void Stop()
    {
        stop_server = true;
        if (svr != nullptr)
            svr->stop();
    }

    void StartDownloadThread()
    {
        pthread_create(&bg_download_thread, NULL, DownloadFilesThread, NULL);
    }

    void StopDownloadThread()
    {
        stop_download = true;
        pthread_cancel(bg_download_thread);
    }

    bool IsStarted()
    {
        httplib::Client client = httplib::Client("http://127.0.0.1:6701");
        if (auto res = client.Get("/version"))
        {
            return true;
        }
        return false;
    }
}
