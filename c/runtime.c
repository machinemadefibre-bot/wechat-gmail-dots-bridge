#include "store.h"
#include "mailbox.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum Job { RECEIVE, SUBMIT, COLLECT, DELIVER, LISTEN, JOB_COUNT };

enum {
    SEARCH_OVERLAP = 3600,
    REPLY_WINDOW = 86400,
    MAIL_ACTIVE_HZ = 10,
    MAIL_IDLE_INTERVAL = 1,
    MAIL_ACTIVE_WINDOW = 120,
    MAIL_RECONCILE_INTERVAL = 600,
    QUOTA_SECONDS = 60,
    QUOTA_PER_MINUTE = 6000,
    RECHECK_INTERVAL = 12,
    WAKE_MAIL_HINT = 1u << JOB_COUNT
};

#define MAIL_ACTIVE_INTERVAL (1.0 / MAIL_ACTIVE_HZ)

typedef struct {
    /* Account configs are only used on the main thread while opening each provider. */
    const char *database;
    pthread_mutex_t mutex;
    pthread_cond_t wake;
    atomic_int stopped;
    atomic_int failed;
    uint64_t revision[JOB_COUNT];
    double active_until;
    int64_t sent_ms, reply_ms;
    int mail_mode;
    double report_at;
    uint64_t completed_checks;
    uint64_t quota_limit;
    struct {
        double expires;
        uint64_t units, baseline;
    } quota[QUOTA_SECONDS + 1];
    int sender_only;
    int standard_mail;
    Mailbox *submit_mailbox;
    PubSub *subscriber;
    int pull_live;
    int notice_pending;
    uint64_t notice_history;
    uint64_t notice_generation;
} Runtime;

typedef struct {
    Store *store;
    const char *task;
    int64_t started_ms;
} Submission;

typedef struct {
    Runtime *runtime;
    enum Job job;
    Gmail *gmail;
    Mailbox *mailbox;
    WeChat *wechat;
    SpoolPool *spool;
    uint8_t text[BRIDGE_TEXT_CAPACITY + 1];
    int gmail_checked;
    int stages_pending;
    int scope_changed;
    int64_t catchup_until;
    Submission *submission;
    uint64_t rechecking_from;
    int primary_available;
    uint64_t warm_revision;
} Worker;

typedef struct {
    CURLSH *handle;
    pthread_mutex_t locks[CURL_LOCK_DATA_LAST];
    size_t count;
} TlsCache;

static void lock_cache(CURL *curl, curl_lock_data type, curl_lock_access access, void *user)
{
    (void)curl;
    (void)access;
    TlsCache *cache = user;
    if ((size_t)type < cache->count)
        pthread_mutex_lock(&cache->locks[type]);
}

static void unlock_cache(CURL *curl, curl_lock_data type, void *user)
{
    (void)curl;
    TlsCache *cache = user;
    if ((size_t)type < cache->count)
        pthread_mutex_unlock(&cache->locks[type]);
}

static void close_cache(TlsCache *cache)
{
    if (cache->handle)
        curl_share_cleanup(cache->handle);
    cache->handle = NULL;
    while (cache->count)
        pthread_mutex_destroy(&cache->locks[--cache->count]);
}

static void open_cache(TlsCache *cache)
{
    while (cache->count < CURL_LOCK_DATA_LAST) {
        if (pthread_mutex_init(&cache->locks[cache->count], NULL) != 0) {
            close_cache(cache);
            return;
        }
        cache->count++;
    }
    cache->handle = curl_share_init();
    if (!cache->handle || curl_share_setopt(cache->handle, CURLSHOPT_USERDATA, cache) != CURLSHE_OK ||
        curl_share_setopt(cache->handle, CURLSHOPT_LOCKFUNC, lock_cache) != CURLSHE_OK ||
        curl_share_setopt(cache->handle, CURLSHOPT_UNLOCKFUNC, unlock_cache) != CURLSHE_OK ||
        curl_share_setopt(cache->handle, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS) != CURLSHE_OK ||
        curl_share_setopt(cache->handle, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION) != CURLSHE_OK)
        close_cache(cache);
}

static double now_at(clockid_t clock)
{
    struct timespec stamp;
    if (clock_gettime(clock, &stamp) != 0)
        return (double)time(NULL);
    return (double)stamp.tv_sec + stamp.tv_nsec / 1e9;
}

static int64_t unix_ms(void)
{
    struct timespec stamp;
    if (clock_gettime(CLOCK_REALTIME, &stamp) != 0)
        return (int64_t)time(NULL) * 1000;
    return (int64_t)stamp.tv_sec * 1000 + stamp.tv_nsec / 1000000;
}

static double wall(void)
{
    return now_at(CLOCK_REALTIME);
}

static double monotonic(void)
{
    return now_at(CLOCK_MONOTONIC);
}

static int running(const Runtime *runtime)
{
    return !atomic_load_explicit(&runtime->stopped, memory_order_relaxed);
}

static int mailbox_running(void *context)
{
    return running(context);
}

static void log_error(const Runtime *runtime, const BridgeError *error)
{
    if (!running(runtime))
        return;
    fprintf(stderr, "WARN %s%s%s (HTTP %ld, code %d)\n", error->service ? error->service : "转发",
            error->reason ? "：" : "", error->reason ? error->reason : "",
            error->http_status, error->remote_code);
}

static void log_store(const Runtime *runtime, const Store *store)
{
    BridgeError error = {"SQLite", 0, 0,
                         store->db ? sqlite3_errstr(sqlite3_extended_errcode(store->db)) : "无法打开状态库"};
    log_error(runtime, &error);
}

static uint64_t revision(Runtime *runtime, enum Job job)
{
    pthread_mutex_lock(&runtime->mutex);
    uint64_t current = runtime->revision[job];
    pthread_mutex_unlock(&runtime->mutex);
    return current;
}

static int continue_mail_warming(void *context)
{
    Worker *worker = context;
    return running(worker->runtime) && revision(worker->runtime, SUBMIT) == worker->warm_revision;
}

/* The server can finish a lookup before acknowledging a concurrent send, or vice versa. */
static void update_mail_window(Runtime *runtime, int64_t sent_ms, int64_t reply_ms,
                               int64_t wall_ms, double now)
{
    if (reply_ms > runtime->reply_ms)
        runtime->reply_ms = reply_ms;
    if (sent_ms > runtime->sent_ms) {
        runtime->sent_ms = sent_ms;
        double age = wall_ms > sent_ms ? (double)(wall_ms - sent_ms) / 1000.0 : 0;
        runtime->active_until = age < MAIL_ACTIVE_WINDOW ? now + (MAIL_ACTIVE_WINDOW - age) : 0;
    }
    if (runtime->reply_ms >= runtime->sent_ms)
        runtime->active_until = 0;
}

static int restore_mail_window(Runtime *runtime, Store *store)
{
    char *sent = NULL, *reply = NULL;
    int rc = store_get(store, "mail_sent_ms", &sent);
    if (rc == 0)
        rc = store_get(store, "mail_reply_ms", &reply);
    uint64_t s = gmail_history_id(sent), r = gmail_history_id(reply);
    if (rc == 0 && s <= INT64_MAX && r <= INT64_MAX)
        update_mail_window(runtime, (int64_t)s, (int64_t)r, unix_ms(), monotonic());
    free(sent);
    free(reply);
    return rc;
}

static void wake_jobs(Runtime *runtime, unsigned jobs, int64_t sent_ms, int64_t reply_ms)
{
    pthread_mutex_lock(&runtime->mutex);
    if ((jobs & WAKE_MAIL_HINT) && runtime->standard_mail && runtime->pull_live)
        jobs &= ~(1u << COLLECT);
    for (unsigned job = 0; job < JOB_COUNT; job++) {
        if (jobs & (1u << job))
            runtime->revision[job]++;
    }
    if ((jobs & (1u << SUBMIT)) && runtime->submit_mailbox)
        mailbox_wake(runtime->submit_mailbox);
    if (sent_ms || reply_ms)
        update_mail_window(runtime, sent_ms, reply_ms, unix_ms(), monotonic());
    pthread_cond_broadcast(&runtime->wake);
    pthread_mutex_unlock(&runtime->mutex);
}

/* A bucket expires 60 seconds after its last charge. The extra slot avoids reusing a live bucket. */
static double quota_snapshot(Runtime *runtime, double now, uint64_t *used, uint64_t *baseline)
{
    double next = now + QUOTA_SECONDS;
    *used = *baseline = 0;
    for (size_t i = 0; i <= QUOTA_SECONDS; ++i) {
        if (runtime->quota[i].expires <= now) {
            runtime->quota[i].units = runtime->quota[i].baseline = 0;
        } else {
            *used += runtime->quota[i].units;
            *baseline += runtime->quota[i].baseline;
            if (runtime->quota[i].expires < next)
                next = runtime->quota[i].expires;
        }
    }
    return next;
}

static double mail_interval(uint64_t limit, uint64_t used, uint64_t baseline, unsigned cost,
                            double release_after, int active)
{
    /* Protect sends and replies. For a fallback list, a full two-minute reserve can exceed
       a minute's entire allowance, so reserve one rolling minute of fast probes instead. */
    const unsigned traffic = GMAIL_SEND + GMAIL_METADATA + GMAIL_BODY + GMAIL_ATTACHMENT;
    uint64_t ordinary = (uint64_t)cost * QUOTA_SECONDS;
    uint64_t fast = ordinary * MAIL_ACTIVE_HZ;
    uint64_t window = (uint64_t)cost * MAIL_ACTIVE_WINDOW * MAIL_ACTIVE_HZ;
    uint64_t budget = limit;
    if (!active || limit >= traffic + fast)
        budget = limit > traffic ? limit - traffic : 0;
    if (!active && budget >= window + ordinary)
        budget -= window;
    else if (!active && budget >= fast + ordinary)
        budget -= fast;

    /* A steady stream of probes replaces itself as the window rolls. Discount it once,
       while counting every page, retry, send, metadata fetch and attachment separately. */
    uint64_t extra = used > baseline ? used - baseline : 0;
    double interval = release_after;
    if (budget >= cost && used <= budget - cost && extra < budget) {
        double paced = (double)ordinary / (double)(budget - extra);
        if (paced < interval)
            interval = paced;
    }
    double minimum = active ? MAIL_ACTIVE_INTERVAL : MAIL_IDLE_INTERVAL;
    return interval > minimum ? interval : minimum;
}

static double next_mail_interval(Runtime *runtime, int watch_live)
{
    pthread_mutex_lock(&runtime->mutex);
    double now = monotonic();
    uint64_t used, baseline;
    double release = quota_snapshot(runtime, now, &used, &baseline);
    int active = now < runtime->active_until;
    int pending = watch_live && runtime->notice_pending;
    int urgent = active || pending;
    double interval = mail_interval(runtime->quota_limit, used, baseline,
                                    watch_live ? GMAIL_HISTORY : GMAIL_LIST, release - now, urgent);
    int slow = interval > (urgent ? MAIL_ACTIVE_INTERVAL : MAIL_IDLE_INTERVAL);
    int mode = (active ? 1 : 2) + (slow ? 2 : 0);
    int changed = runtime->mail_mode != mode;
    runtime->mail_mode = mode;
    if (!runtime->report_at)
        runtime->report_at = now;
    double elapsed = now - runtime->report_at;
    int report = elapsed >= QUOTA_SECONDS;
    double rate = 0;
    if (report) {
        rate = (double)runtime->completed_checks / elapsed;
        runtime->completed_checks = 0;
        runtime->report_at = now;
    }
    ++runtime->completed_checks;
    pthread_mutex_unlock(&runtime->mutex);
    if (changed)
        fprintf(stderr, "INFO Gmail %s%s，补查间隔 %.2f 秒，近一分钟本进程估算 %" PRIu64 "/%" PRIu64 " 单位\n",
                active ? "等待回信" : "常规查信", slow ? "，配额余量较低" : "", interval, used, runtime->quota_limit);
    if (report)
        fprintf(stderr, "INFO Gmail 实际同步 %.2f 次/秒，近一分钟本进程估算 %" PRIu64 "/%" PRIu64 " 单位\n",
                rate, used, runtime->quota_limit);
    return interval;
}

/* A single blocking pull holds one batch until a scan reaches its watermark. */
static void pull_state(Runtime *runtime, int available, int has_batch, uint64_t history)
{
    pthread_mutex_lock(&runtime->mutex);
    int changed = available != runtime->pull_live;
    runtime->pull_live = available;
    if (has_batch) {
        runtime->notice_pending = 1;
        runtime->notice_history = history;
        runtime->notice_generation++;
    }
    if (changed || has_batch) {
        runtime->revision[COLLECT]++;
        pthread_cond_broadcast(&runtime->wake);
    }
    pthread_mutex_unlock(&runtime->mutex);
    if (changed && running(runtime))
        fprintf(stderr, "INFO Gmail Pub/Sub pull %s\n", available ? "已连接" : "暂时中断，已启用补查");
}

static uint64_t observe_mail(Runtime *runtime, uint64_t *generation)
{
    pthread_mutex_lock(&runtime->mutex);
    uint64_t revision_at_start = runtime->revision[COLLECT];
    *generation = runtime->notice_generation;
    pthread_mutex_unlock(&runtime->mutex);
    return revision_at_start;
}

static void confirm_notice(Runtime *runtime, uint64_t through, uint64_t generation)
{
    pthread_mutex_lock(&runtime->mutex);
    if (runtime->notice_pending && generation == runtime->notice_generation &&
        (runtime->sender_only || through >= runtime->notice_history)) {
        runtime->notice_pending = 0;
        runtime->revision[LISTEN]++;
        pthread_cond_broadcast(&runtime->wake);
    }
    pthread_mutex_unlock(&runtime->mutex);
}

static void wait_for_work(Runtime *runtime, enum Job job, uint64_t observed, double deadline)
{
    pthread_mutex_lock(&runtime->mutex);
    while (running(runtime) && (job == JOB_COUNT || runtime->revision[job] == observed)) {
        if (!isfinite(deadline)) {
            pthread_cond_wait(&runtime->wake, &runtime->mutex);
            continue;
        }
        double now = monotonic();
        if (deadline <= now)
            break;
        double target = deadline <= now + REPLY_WINDOW ? deadline : now + REPLY_WINDOW;
        time_t seconds = (time_t)target;
        struct timespec timeout = {seconds, (long)((target - (double)seconds) * 1e9)};
        if (pthread_cond_timedwait(&runtime->wake, &runtime->mutex, &timeout) != 0)
            break;
    }
    pthread_mutex_unlock(&runtime->mutex);
}

static int reserve_quota(Runtime *runtime, unsigned cost, int primary, BridgeError *error)
{
    if (cost > runtime->quota_limit)
        return bridge_error(error, "Gmail", 0, BRIDGE_NOT_SUBMITTED, "request exceeds quota_per_minute");
    int waiting = 0;
    while (running(runtime)) {
        pthread_mutex_lock(&runtime->mutex);
        double now = monotonic();
        uint64_t used, baseline;
        double release = quota_snapshot(runtime, now, &used, &baseline);
        if (used <= runtime->quota_limit - cost) {
            size_t slot = (uint64_t)now % (QUOTA_SECONDS + 1);
            runtime->quota[slot].expires = now + QUOTA_SECONDS;
            runtime->quota[slot].units += cost;
            if (primary)
                runtime->quota[slot].baseline += cost;
            pthread_mutex_unlock(&runtime->mutex);
            return 0;
        }
        pthread_mutex_unlock(&runtime->mutex);
        if (!waiting)
            fprintf(stderr, "INFO Gmail 等待分钟额度释放，本进程估算 %" PRIu64 "/%" PRIu64 " 单位\n",
                    used, runtime->quota_limit);
        waiting = 1;
        wait_for_work(runtime, JOB_COUNT, 0, release);
    }
    return bridge_error(error, "Gmail", 0, BRIDGE_NOT_SUBMITTED, "stopped before request");
}

static int before_submit(void *context, BridgeError *error)
{
    Worker *worker = context;
    Submission *send = worker->submission;
    int64_t started_ms = unix_ms();
    if (!send || !running(worker->runtime) ||
        store_task_begin(send->store, send->task, started_ms, wall() + RECHECK_INTERVAL))
        return bridge_error(error, "SQLite", 0, BRIDGE_NOT_SUBMITTED, "cannot record submission");
    send->started_ms = started_ms;
    return 0;
}

static int before_request(void *context, unsigned cost, int sending, BridgeError *error)
{
    Worker *worker = context;
    int primary = worker->primary_available && (cost == GMAIL_HISTORY || cost == GMAIL_LIST);
    if (reserve_quota(worker->runtime, cost, primary, error))
        return -1;
    if (primary)
        worker->primary_available = 0;
    return sending ? before_submit(worker, error) : 0;
}

static double on_wall(double deadline)
{
    if (!isfinite(deadline))
        return INFINITY;
    double delta = deadline - wall();
    return monotonic() + (delta > 0 ? delta : 0);
}

static unsigned backoff(unsigned delay)
{
    return delay < 60 ? delay * 2 : 120;
}

static double retry_deadline(unsigned delay, double resume_at)
{
    double local = monotonic() + delay;
    return local > resume_at ? local : resume_at;
}

static void listen_mail(Runtime *runtime)
{
    unsigned delay = 2;
    int first_ack = 1;
    while (running(runtime)) {
        double started = monotonic();
        uint64_t observed = revision(runtime, LISTEN), history = 0;
        json_object *ack = NULL;
        BridgeError error = {0};
        int rc = pubsub_pull(runtime->subscriber, &ack, &history, &error);
        if (rc == 0) {
            pull_state(runtime, 1, ack != NULL, history);
            if (ack) {
                /* A stale/redelivered hint or a slow Gmail scan must not block later batches forever. */
                wait_for_work(runtime, LISTEN, observed, monotonic() + 30);
                pthread_mutex_lock(&runtime->mutex);
                int confirmed = !runtime->notice_pending;
                runtime->notice_pending = 0;
                pthread_mutex_unlock(&runtime->mutex);
                if (confirmed && running(runtime)) {
                    rc = pubsub_ack(runtime->subscriber, ack, &error);
                    if (rc == 0 && history && first_ack) {
                        fprintf(stderr, "INFO Gmail Pub/Sub 首批通知已同步并确认\n");
                        first_ack = 0;
                    }
                }
            } else {
                /* Re-arm immediately after a long pull. Avoid a busy loop on immediate empty replies. */
                wait_for_work(runtime, JOB_COUNT, 0, started + 1);
            }
        }
        json_object_put(ack);
        if (rc == 0) {
            delay = 2;
        } else {
            pull_state(runtime, 0, 0, 0);
            log_error(runtime, &error);
            wait_for_work(runtime, JOB_COUNT, 0, retry_deadline(delay, pubsub_retry_at(runtime->subscriber)));
            delay = backoff(delay);
        }
    }
}

static double retry_at(unsigned attempts)
{
    unsigned delay = RECHECK_INTERVAL << (attempts < 9 ? attempts : 9);
    return wall() + (delay < 3600 ? delay : 3600);
}

static int check_mail(Worker *worker, BridgeError *error)
{
    if (worker->gmail_checked)
        return 0;
    int result = worker->mailbox ? mailbox_ensure_token(worker->mailbox, error)
                                : gmail_check_account(worker->gmail, error);
    if (result < 0)
        return -1;
    worker->gmail_checked = 1;
    return 0;
}

static int ensure_mail_token(Worker *worker, BridgeError *error)
{
    return worker->mailbox ? mailbox_ensure_token(worker->mailbox, error)
                           : gmail_ensure_token(worker->gmail, error);
}

static double mail_retry_at(const Worker *worker)
{
    return worker->mailbox ? mailbox_retry_at(worker->mailbox) : gmail_retry_at(worker->gmail);
}

static int fetch_mail_file(Worker *worker, const char *source_id, const Attachment *file,
                            Spool *destination, BridgeError *error)
{
    return worker->mailbox ? mailbox_fetch_staged(worker->mailbox, source_id, file, destination, error)
                           : gmail_fetch_staged(worker->gmail, source_id, file, destination, error);
}

static int read_mail_reply(Worker *worker, const char *source_id, Reply *reply, BridgeError *error)
{
    return worker->mailbox ? mailbox_read_reply(worker->mailbox, source_id, reply, error)
                           : gmail_read_reply(worker->gmail, source_id, reply, error);
}

static void receive_wechat(Worker *worker, Store *store)
{
    Runtime *runtime = worker->runtime;
    BridgeError error = {0};
    if (wechat_notify(worker->wechat, &error) < 0)
        log_error(runtime, &error);
    unsigned delay = 2;
    while (running(runtime)) {
        char *cursor = NULL;
        json_object *response = NULL;
        int accepted = 0, queued = 0;
        error = (BridgeError){0};
        int rc = store_get(store, "cursor", &cursor);
        if (rc < 0) {
            log_store(runtime, store);
        } else if (wechat_poll(worker->wechat, cursor ? cursor : "", &response, &error) < 0) {
            log_error(runtime, &error);
            rc = -1;
        } else if ((rc = store_receive_tasks(store, worker->wechat, response, wall(), &accepted, &queued)) < 0) {
            log_store(runtime, store);
        }
        free(cursor);
        json_object_put(response);
        if (rc == 0) {
            if (accepted) {
                unsigned jobs = (1u << DELIVER) | (1u << COLLECT) | WAKE_MAIL_HINT;
                if (queued)
                    jobs |= 1u << SUBMIT;
                wake_jobs(runtime, jobs, 0, 0);
            }
            delay = 2;
        } else {
            wait_for_work(runtime, JOB_COUNT, 0, monotonic() + (error.remote_code == -14 ? 3600 : delay));
            delay = backoff(delay);
        }
    }
}

typedef struct {
    StagedFile *files;
    size_t count;
} TaskFiles;

static void close_task_files(Worker *worker, TaskFiles *files, int keep, size_t unavailable)
{
    for (size_t i = 0; i < files->count; i++) {
        StagedFile *file = &files->files[i];
        BridgeError error = {0};
        if (keep && i != unavailable && spool_keep(file->source, &error) < 0)
            log_error(worker->runtime, &error);
        spool_close(file->source);
        free(file->name);
    }
    free(files->files);
}

static int drain_cleanup(Store *store, SpoolPool *pool, BridgeError *error)
{
    for (;;) {
        char *key = NULL;
        if (store_cleanup_next(store, &key) < 0)
            return bridge_error(error, "SQLite", 0, 0, "无法读取附件清理记录");
        if (!key)
            return 0;
        int rc = spool_forget(pool, key, error);
        if (rc == 0 && store_cleanup_done(store, key) < 0)
            rc = bridge_error(error, "SQLite", 0, 0, "无法确认附件清理记录");
        free(key);
        if (rc < 0)
            return -1;
    }
}

static void cleanup_staged(Worker *worker, Store *store)
{
    BridgeError error = {0};
    if (drain_cleanup(store, worker->spool, &error) < 0)
        log_error(worker->runtime, &error);
}

static int download_task_files(Worker *worker, Store *store, const Task *task, TaskFiles *files,
                               size_t *failed_position, BridgeError *error)
{
    json_object *descriptors = NULL;
    if (store_task_files(store, task->id, &descriptors) < 0)
        return bridge_error(error, "SQLite", 0, 0, "无法读取任务附件信息");
    size_t count = json_object_array_length(descriptors);
    int result = 0;
    if (count > SIZE_MAX / sizeof *files->files || (count && !(files->files = calloc(count, sizeof *files->files)))) {
        result = bridge_error(error, "内存", 0, 0, "无法分配任务附件信息");
    } else {
        files->count = count;
        for (size_t i = 0; result == 0 && i < count; i++) {
            char key[97];
            int written = snprintf(key, sizeof key, "t-%s-%zu", task->id, i);
            if (written < 0 || (size_t)written >= sizeof key) {
                result = bridge_error(error, "附件暂存", 0, 0, "任务附件标识过长");
                break;
            }
            *failed_position = i;
            StagedFile *file = &files->files[i];
            const json_object *descriptor = json_object_array_get_idx(descriptors, i);
            size_t expected;
            result = wechat_file_info(descriptor, &file->name, &expected, error);
            if (result == 0) {
                file->source = spool_open(worker->spool, key, expected, error);
                if (!file->source) {
                    result = -1;
                } else if (!spool_is_ready(file->source)) {
                    result = wechat_download_stream(worker->wechat, descriptor, spool_http_write, file->source, error);
                    if (result == 0)
                        result = spool_seal(file->source, error);
                }
            }
        }
    }
    json_object_put(descriptors);
    return result;
}

static int accept_sent(Worker *worker, Store *store, const char *task, const char *message_id,
                       int64_t attempt_ms)
{
    int64_t sent_ms = worker->mailbox ? mailbox_sent_ms(worker->mailbox) : gmail_sent_ms(worker->gmail);
    if (!sent_ms)
        sent_ms = attempt_ms;
    int result = store_task_finish_at(store, task, message_id, sent_ms);
    if (result == 0)
        wake_jobs(worker->runtime, (1u << COLLECT) | WAKE_MAIL_HINT, sent_ms, 0);
    return result;
}

static int reconcile_task(Worker *worker, Store *store, const Task *task)
{
    BridgeError error = {0};
    char *sent = NULL;
    int result = check_mail(worker, &error);
    if (result == 0)
        result = worker->mailbox ? mailbox_recover(worker->mailbox, task->id, &sent, &error)
                                 : gmail_recover(worker->gmail, task->id, &sent, &error);
    if (result < 0)
        log_error(worker->runtime, &error);
    int rc = sent ? accept_sent(worker, store, task->id, sent, task->attempt_ms)
                  : store_task_pending(store, task->id, 1, retry_at(task->checks), task->checks + 1);
    if (sent && rc == 0)
        cleanup_staged(worker, store);
    free(sent);
    return rc;
}

static int submit_task(Worker *worker, Store *store, const Task *task)
{
    BridgeError error = {0};
    TaskFiles files = {0};
    size_t failed_position = 0;
    char *sent = NULL;
    int completed = 0, unavailable = 0;
    int result;
    if (check_mail(worker, &error) < 0 || ensure_mail_token(worker, &error) < 0 ||
        download_task_files(worker, store, task, &files, &failed_position, &error) < 0) {
        log_error(worker->runtime, &error);
        if (error.remote_code == BRIDGE_SOURCE_UNAVAILABLE) {
            result = store_task_unavailable(store, task->id, failed_position);
            unavailable = result == 0;
        } else {
            result = store_task_pending(store, task->id, 0, retry_at(task->checks), task->checks + 1);
        }
        goto done;
    }
    if (!running(worker->runtime)) {
        result = 0;
        goto done;
    }

    Submission submission = {.store = store, .task = task->id};
    worker->submission = &submission;
    const char *text = task->text ? task->text : "";
    int rc = worker->mailbox ? mailbox_send_staged(worker->mailbox, task->id, text, files.files,
                                                   files.count, &sent, &error)
                             : gmail_send_staged(worker->gmail, task->id, text, files.files,
                                                 files.count, &sent, &error);
    worker->submission = NULL;
    result = 0;
    if (rc == 0 && sent) {
        result = accept_sent(worker, store, task->id, sent, submission.started_ms);
        completed = result == 0;
        goto done;
    }
    log_error(worker->runtime, &error);
    long status = error.http_status;
    if (!submission.started_ms || error.remote_code == BRIDGE_NOT_SUBMITTED ||
        (!worker->mailbox && (status == 401 || status == 403 || status == 429 ||
                              (error.service && !strcmp(error.service, "Gmail MIME")))))
        result = store_task_pending(store, task->id, 0, retry_at(task->checks), task->checks + 1);
    else if (!worker->mailbox && (status == 400 || status == 404 || status == 413 || status == 422))
        result = store_task_finish(store, task->id, NULL);
done:
    free(sent);
    close_task_files(worker, &files, !completed, unavailable ? failed_position : SIZE_MAX);
    if ((completed && files.count) || unavailable)
        cleanup_staged(worker, store);
    return result;
}

static double next_refresh(Worker *worker, double earliest)
{
    double ready = worker->gmail_checked ? (double)(worker->mailbox ? mailbox_refresh_at(worker->mailbox)
                                                                  : gmail_refresh_at(worker->gmail)) : 0;
    return earliest > ready ? earliest : ready;
}

static void refresh_mail_connection(Worker *worker, uint64_t observed,
                                      double *refresh_retry, unsigned *delay)
{
    BridgeError error = {0};
    worker->warm_revision = observed;
    if (check_mail(worker, &error) == 0 && ensure_mail_token(worker, &error) == 0 &&
        (!worker->mailbox || mailbox_warm_submit(worker->mailbox, &error) == 0)) {
        *refresh_retry = 0;
        *delay = 2;
    } else {
        log_error(worker->runtime, &error);
        *refresh_retry = retry_deadline(*delay, mail_retry_at(worker));
        *delay = backoff(*delay);
    }
}

static void submit_tasks(Worker *worker, Store *store)
{
    Runtime *runtime = worker->runtime;
    double refresh_retry = 0;
    unsigned delay = 2;
    while (running(runtime)) {
        uint64_t observed = revision(runtime, SUBMIT);
        if (!worker->mailbox && monotonic() >= next_refresh(worker, refresh_retry))
            refresh_mail_connection(worker, observed, &refresh_retry, &delay);
        Task task = {0};
        bytes_use_fixed(&task.text_buffer, worker->text, sizeof worker->text);
        double due;
        int rc = store_next_task(store, wall(), &task, &due);
        if (rc == 0 && task.id)
            rc = task.unknown ? reconcile_task(worker, store, &task) : submit_task(worker, store, &task);
        int idle = !task.id;
        task_clear(&task);
        if (rc == 0 && idle && worker->mailbox && monotonic() >= next_refresh(worker, refresh_retry))
            refresh_mail_connection(worker, observed, &refresh_retry, &delay);
        if (rc < 0) {
            log_store(runtime, store);
            wait_for_work(runtime, SUBMIT, observed, monotonic() + 2);
        } else if (idle) {
            double work_due = on_wall(due);
            double refresh_due = next_refresh(worker, refresh_retry);
            wait_for_work(runtime, SUBMIT, observed, work_due < refresh_due ? work_due : refresh_due);
        }
    }
}

typedef struct {
    char *id;
    int64_t received;
} Mail;

typedef struct {
    Mail *items;
    size_t count;
    size_t capacity;
    json_object *checked;
    int label_pending;
} MailBatch;

static int add_mail(MailBatch *batch, const char *id, int64_t received)
{
    if (batch->count == batch->capacity) {
        size_t capacity = batch->capacity ? batch->capacity : 8;
        if (batch->capacity) {
            if (capacity > SIZE_MAX / sizeof *batch->items / 2)
                return -1;
            capacity *= 2;
        }
        Mail *items = realloc(batch->items, capacity * sizeof *items);
        if (!items)
            return -1;
        batch->items = items;
        batch->capacity = capacity;
    }
    char *copy = strdup(id);
    if (!copy)
        return -1;
    batch->items[batch->count++] = (Mail){copy, received};
    return 0;
}

static int compare_mail(const void *left, const void *right)
{
    const Mail *a = left;
    const Mail *b = right;
    return a->received < b->received ? -1 : a->received > b->received ? 1 : strcmp(a->id, b->id);
}

static void clear_mail(MailBatch *batch)
{
    for (size_t i = 0; i < batch->count; i++)
        free(batch->items[i].id);
    free(batch->items);
    json_object_put(batch->checked);
}

static int read_cursor(Store *store, int64_t *begin_ms, double *since)
{
    char *begin = NULL, *previous = NULL;
    int rc = store_get(store, "mail_start_ms", &begin);
    if (!rc)
        rc = store_get(store, "mail_since", &previous);
    if (rc == 0 && begin && previous) {
        char *end = NULL;
        errno = 0;
        intmax_t start = strtoimax(begin, &end, 10);
        rc = (errno || *end || end == begin || start <= 0 || start > INT64_MAX) ? -1 : 0;
        *begin_ms = (int64_t)start;
        errno = 0;
        double checkpoint = strtod(previous, &end);
        if (errno || *end || end == previous || !isfinite(checkpoint) || checkpoint < 0 ||
            checkpoint >= (double)INT64_MAX)
            rc = -1;
        *since = checkpoint;
    } else {
        rc = -1;
    }
    free(begin);
    free(previous);
    return rc;
}

enum MailSource { MAIL_SEARCH, MAIL_HISTORY, MAIL_MAILBOX, MAIL_LABELED, MAIL_CATCHUP, MAIL_SENDER_BACKFILL };

static int remember_event(MailBatch *batch, const char *id)
{
    if (!batch->checked && !(batch->checked = json_object_new_object()))
        return -1;
    if (json_object_object_get_ex(batch->checked, id, NULL))
        return 1;
    return json_object_object_add(batch->checked, id, NULL);
}

static int collect_messages(Worker *worker, Store *store, int64_t begin_ms, json_object *messages,
                            enum MailSource source, int *at_start, MailBatch *batch, BridgeError *error)
{
    if (!messages)
        return 0;
    if (!json_object_is_type(messages, json_type_array))
        return bridge_error(error, "Gmail", 0, 0, "邮件列表格式无效");
    size_t count = json_object_array_length(messages);
    for (size_t i = 0; i < count && running(worker->runtime); i++) {
        json_object *entry = json_object_array_get_idx(messages, i);
        int event = source == MAIL_HISTORY || source == MAIL_LABELED;
        json_object *message = event ? json_field(entry, "message") : entry;
        const char *label = gmail_label(worker->gmail);
        if (source == MAIL_LABELED && (!label || !gmail_has_label(entry, label)))
            continue;
        if (source == MAIL_HISTORY && label && json_field(message, "labelIds") &&
            !gmail_has_label(message, label))
            continue;
        const char *id = json_string(message, "id");
        if (!id || !*id) {
            if (source != MAIL_SEARCH)
                return bridge_error(error, "Gmail", 0, 0, "邮件标识不可读");
            continue;
        }
        if (event && label) {
            int repeated = remember_event(batch, id);
            if (repeated < 0)
                return bridge_error(error, "内存", 0, 0, "无法记录邮件变更");
            if (repeated)
                continue;
        }
        int seen = 0;
        if (store_reply_seen(store, id, &seen) < 0)
            return bridge_error(error, "SQLite", 0, 0, "无法查询已接收邮件");
        if (seen)
            continue;
        int64_t received = 0, internal = 0;
        if (source == MAIL_CATCHUP) {
            if (gmail_inspect_before_filter(worker->gmail, id, &received, error))
                return -1;
            if (received >= worker->catchup_until)
                continue;
        } else {
            int status = gmail_inspect_message(worker->gmail, id, &received, &internal, error);
            if (status < 0)
                return -1;
            if (status == GMAIL_LABEL_PENDING && internal > begin_ms)
                batch->label_pending = 1;
        }
        /* messages.list is newest first by Gmail internalDate. A deleted entry has no date. */
        if (source == MAIL_MAILBOX && internal > 0 && internal <= begin_ms) {
            *at_start = 1;
            break;
        }
        if (received > begin_ms && add_mail(batch, id, received) < 0)
            return bridge_error(error, "内存", 0, 0, "无法记录待处理邮件");
    }
    return 0;
}

static int collect_page(Worker *worker, Store *store, int64_t begin_ms, json_object *page,
                        enum MailSource source, uint64_t start, uint64_t *through, int *at_start,
                        MailBatch *batch, BridgeError *error)
{
    if (source != MAIL_HISTORY)
        return collect_messages(worker, store, begin_ms, json_field(page, "messages"), source,
                                at_start, batch, error);
    const char *next = json_string(page, "nextPageToken");
    if (!next || !*next) {
        *through = gmail_history_id(json_string(page, "historyId"));
        if (*through < start)
            return bridge_error(error, "Gmail history", 0, 0, "invalid mailbox history watermark");
    }
    json_object *records = json_field(page, "history");
    if (!records)
        return 0;
    if (!json_object_is_type(records, json_type_array))
        return bridge_error(error, "Gmail history", 0, 0, "invalid history records");
    size_t count = json_object_array_length(records);
    for (size_t i = 0; i < count; i++) {
        json_object *record = json_object_array_get_idx(records, i);
        if (!json_object_is_type(record, json_type_object))
            return bridge_error(error, "Gmail history", 0, 0, "invalid history record");
        if (collect_messages(worker, store, begin_ms, json_field(record, "messagesAdded"), source,
                             at_start, batch, error))
            return -1;
        if (gmail_label(worker->gmail) &&
            collect_messages(worker, store, begin_ms, json_field(record, "labelsAdded"), MAIL_LABELED,
                             at_start, batch, error))
            return -1;
    }
    return 0;
}

static Spool *open_reply_source(Worker *worker, const char *client_id, size_t expected, BridgeError *error)
{
    char key[97];
    int written = snprintf(key, sizeof key, "r-%s", client_id);
    if (written < 0 || (size_t)written >= sizeof key) {
        bridge_error(error, "附件暂存", 0, 0, "回信附件标识过长");
        return NULL;
    }
    return spool_open(worker->spool, key, expected, error);
}

static int needs_staging(const Attachment *file)
{
    return !file->id && (!file->size_known || file->size >= BRIDGE_FILE_CAPACITY);
}

static int release_stages(Worker *worker, Store *store, BridgeError *error)
{
    if (!worker->stages_pending)
        return 0;
    if (store_release_stages(store) < 0)
        return bridge_error(error, "SQLite", 0, 0, "无法释放已登记的回信附件");
    worker->stages_pending = 0;
    wake_jobs(worker->runtime, 1u << DELIVER, 0, 0);
    return 0;
}

static void stage_inline_files(Worker *worker, const char *id, const Reply *reply,
                               const OutboxStage *stages, size_t count)
{
    for (size_t i = 0; i < count && running(worker->runtime); i++) {
        if (!*stages[i].client_id)
            continue;
        const Attachment *file = &reply->files[stages[i].position];
        BridgeError error = {0};
        Spool *source = open_reply_source(worker, stages[i].client_id,
                                         file->size_known ? file->size : SIZE_MAX, &error);
        if (!source || fetch_mail_file(worker, id, file, source, &error) < 0)
            log_error(worker->runtime, &error);
        if (spool_keep(source, &error) < 0)
            log_error(worker->runtime, &error);
        spool_close(source);
    }
}

static int queue_reply(Worker *worker, Store *store, const char *id, const char *key,
                        const Reply *reply, BridgeError *error)
{
    size_t count = 0;
    for (size_t i = 0; i < reply->count; i++)
        count += (size_t)needs_staging(&reply->files[i]);

    OutboxStage *stages = NULL;
    if (count) {
        if (count > SIZE_MAX / sizeof *stages || !(stages = calloc(count, sizeof *stages)))
            return bridge_error(error, "内存", 0, 0, "无法登记回信附件暂存位置");
        size_t index = 0;
        for (size_t i = 0; i < reply->count; i++) {
            if (needs_staging(&reply->files[i]))
                stages[index++].position = i;
        }
    }

    /* This connection belongs exclusively to the collector. INSERT OR IGNORE leaves its count unchanged. */
    sqlite3_int64 before = sqlite3_total_changes64(store->db);
    char source_key[97];
    const char *retained = NULL;
    if (worker->mailbox) {
        if (mailbox_source_key(id, source_key) < 0) {
            free(stages);
            return bridge_error(error, "IMAP", 0, 0, "invalid original message identifier");
        }
        retained = source_key;
    }
    int rc = store_reply_key(store, key, id, retained, reply, stages, count);
    if (rc < 0) {
        free(stages);
        return bridge_error(error, "SQLite", 0, 0, "无法保存待发送邮件");
    }
    if (sqlite3_total_changes64(store->db) == before) {
        free(stages);
        return 0;
    }
    if (reply->text.len || reply->count)
        wake_jobs(worker->runtime, 1u << DELIVER, 0, reply->received_ms);
    if (count) {
        worker->stages_pending = 1;
        stage_inline_files(worker, id, reply, stages, count);
        rc = release_stages(worker, store, error);
    }
    free(stages);
    return rc;
}

static int deliver_mail(Worker *worker, Store *store, MailBatch *batch, BridgeError *error)
{
    if (batch->count > 1)
        qsort(batch->items, batch->count, sizeof *batch->items, compare_mail);
    for (size_t i = 0; i < batch->count && running(worker->runtime); i++) {
        Mail *mail = &batch->items[i];
        if (i && !strcmp(mail->id, batch->items[i - 1].id))
            continue;
        Reply reply = {0};
        bytes_use_fixed(&reply.text, worker->text, sizeof worker->text);
        int rc = read_mail_reply(worker, mail->id, &reply, error);
        reply.received_ms = mail->received;
        if (rc < 0 && error->remote_code == BRIDGE_SOURCE_UNAVAILABLE)
            rc = 0;
        if (rc == 0)
            rc = queue_reply(worker, store, mail->id, mail->id, &reply, error);
        reply_clear(&reply);
        if (rc < 0)
            return -1;
    }
    return 0;
}

static int scan_mail(Worker *worker, Store *store, enum MailSource source, uint64_t start,
                     uint64_t *through, BridgeError *error)
{
    double started = wall(), since = 0;
    int64_t begin_ms = 0;
    if (release_stages(worker, store, error) < 0 || check_mail(worker, error) < 0)
        return -1;
    if (read_cursor(store, &begin_ms, &since) < 0)
        return bridge_error(error, "SQLite", 0, 0, "邮件游标不可读");
    char *query = NULL;
    if (source == MAIL_SEARCH || source == MAIL_CATCHUP || source == MAIL_SENDER_BACKFILL) {
        char before[48] = {0};
        int64_t after = source == MAIL_SENDER_BACKFILL ? begin_ms / 1000 : (int64_t)since;
        if (source == MAIL_CATCHUP)
            snprintf(before, sizeof before, " before:%" PRId64, worker->catchup_until / 1000 + 1);
        int width = snprintf(NULL, 0, "from:%s after:%" PRId64 "%s", gmail_dotmail(worker->gmail),
                             after, before);
        query = width >= 0 ? malloc((size_t)width + 1) : NULL;
        if (!query)
            return bridge_error(error, "内存", 0, 0, "无法生成邮件查询");
        snprintf(query, (size_t)width + 1, "from:%s after:%" PRId64 "%s", gmail_dotmail(worker->gmail),
                 after, before);
    }

    MailBatch batch = {0};
    char *page_token = NULL;
    int result = 0, at_start = 0;
    do {
        if (!running(worker->runtime))
            break;
        json_object *page = NULL;
        if (source == MAIL_HISTORY)
            result = gmail_history(worker->gmail, start, page_token, &page, error);
        else if (source == MAIL_CATCHUP)
            result = gmail_list_before_filter(worker->gmail, query, page_token, &page, error);
        else
            result = gmail_list(worker->gmail, query, page_token, &page, error);
        if (result == 0)
            result = collect_page(worker, store, begin_ms, page, source, start, through, &at_start, &batch, error);
        const char *next = json_string(page, "nextPageToken");
        if (result == 0 && !at_start && next && *next) {
            if (page_token && !strcmp(page_token, next)) {
                result = bridge_error(error, "Gmail", 0, 0, "分页游标重复");
            } else {
                free(page_token);
                page_token = strdup(next);
                if (!page_token)
                    result = bridge_error(error, "内存", 0, 0, "无法保存邮件分页游标");
            }
        } else {
            free(page_token);
            page_token = NULL;
        }
        json_object_put(page);
    } while (result == 0 && page_token);
    free(page_token);
    free(query);
    if (result == 0 && running(worker->runtime))
        result = deliver_mail(worker, store, &batch, error);
    int pending = batch.label_pending;
    clear_mail(&batch);
    if (result == 0 && running(worker->runtime) && source == MAIL_HISTORY) {
        /* Labels can arrive before message metadata. Keep the durable cursor and retry the delta.
           If the views still disagree, check current label membership to distinguish a removal. */
        if (pending && worker->rechecking_from != start) {
            worker->rechecking_from = start;
            *through = start;
        } else {
            worker->rechecking_from = 0;
            if (pending)
                result = scan_mail(worker, store, MAIL_MAILBOX, 0, NULL, error);
        }
    } else if (pending && result == 0 && source == MAIL_MAILBOX) {
        return bridge_error(error, "Gmail label", 0, 0, "label metadata pending");
    }
    /* Keep the search overlap on restart without forcing a WAL write on every fast probe. */
    if (source != MAIL_HISTORY && source != MAIL_CATCHUP && result == 0 && running(worker->runtime) &&
        started - SEARCH_OVERLAP >= since + MAIL_RECONCILE_INTERVAL) {
        char checkpoint[40];
        snprintf(checkpoint, sizeof checkpoint, "%.3f", started - SEARCH_OVERLAP);
        if (store_set(store, "mail_since", checkpoint) < 0)
            result = bridge_error(error, "SQLite", 0, 0, "无法保存邮件游标");
    }
    return result;
}

typedef struct {
    double renew_at;
    double label_check_at;
    double reconcile_at;
    double history_retry;
    unsigned renew_delay;
    unsigned history_delay;
    int registered;
} MailWatch;

/* Keep the previously verified scope if an OAuth reauthorization rewrote the private config. */
static int restore_scope(Worker *worker, Store *store, int64_t started_ms)
{
    char *mode = NULL;
    if (store_get(store, "gmail_sender_only", &mode))
        return -1;
    int prior_sender = mode && !strcmp(mode, "1");
    free(mode);
    const char *label = gmail_label(worker->gmail);
    if (worker->runtime->sender_only || (!label && prior_sender)) {
        worker->runtime->sender_only = 1;
        if (!prior_sender && store_set(store, "gmail_sender_only", "1"))
            return -1;
        fprintf(stderr, "INFO Gmail 仅按指定发件人查信\n");
        return 0;
    }
    char *saved = NULL;
    int result = store_get(store, "gmail_label_id", &saved);
    if (!result && !label && saved) {
        result = gmail_set_label(worker->gmail, saved);
    } else if (!result && label && (prior_sender || !saved || strcmp(saved, label))) {
        int64_t begin_ms = 0;
        double since = 0;
        result = read_cursor(store, &begin_ms, &since);
        worker->scope_changed = 1;
        if (begin_ms < started_ms)
            worker->catchup_until = started_ms;
    }
    free(saved);
    return result;
}

static int prepare_scope(Worker *worker, Store *store, MailWatch *watch, BridgeError *error)
{
    const char *label = gmail_label(worker->gmail);
    if (!label)
        return 0;
    if (monotonic() >= watch->label_check_at) {
        if (check_mail(worker, error) || gmail_check_label(worker->gmail, error))
            return -1;
        watch->label_check_at = monotonic() + 86400;
        fprintf(stderr, "INFO Gmail 已核验专用收件标签\n");
    }
    if (!worker->scope_changed)
        return 0;
    if (worker->catchup_until && scan_mail(worker, store, MAIL_CATCHUP, 0, NULL, error))
        return -1;
    if (!running(worker->runtime))
        return -1;
    /* Reset the old scope's anchor first. A crash between writes can only repeat the catch-up. */
    if (store_set(store, "gmail_history_id", "0") || store_set(store, "gmail_label_id", label) ||
        store_set(store, "gmail_sender_only", "0"))
        return bridge_error(error, "SQLite", 0, 0, "无法保存收件标签");
    worker->scope_changed = 0;
    return 0;
}

static int renew_watch(Worker *worker, MailWatch *watch, uint64_t *anchor)
{
    BridgeError error = {0};
    int64_t expires = 0;
    if (!gmail_watch(worker->gmail, pubsub_topic(worker->runtime->subscriber), anchor, &expires, &error)) {
        double remaining = ((double)expires - (double)unix_ms()) / 1000.0;
        if (remaining > 0) {
            double renewal = remaining / 2;
            watch->renew_at = monotonic() + (renewal < 86400 ? renewal : 86400);
            watch->registered = 1;
            watch->renew_delay = 2;
            fprintf(stderr, "INFO Gmail watch 已登记，续订已安排\n");
            return 0;
        }
        bridge_error(&error, "Gmail watch", 0, 0, "expired watch response");
    }
    log_error(worker->runtime, &error);
    *anchor = 0;
    watch->registered = 0;
    watch->renew_at = monotonic() + watch->renew_delay;
    watch->renew_delay = backoff(watch->renew_delay);
    return -1;
}

static int save_history(Store *store, uint64_t head, BridgeError *error)
{
    char value[21];
    snprintf(value, sizeof value, "%" PRIu64, head);
    if (store_set(store, "gmail_history_id", value) < 0)
        return bridge_error(error, "SQLite", 0, 0, "无法保存 Gmail 历史游标");
    return 0;
}

static int advance_history(Worker *worker, Store *store, uint64_t start, uint64_t *through,
                           BridgeError *error)
{
    uint64_t head = 0;
    int rc = scan_mail(worker, store, MAIL_HISTORY, start, &head, error);
    if (rc == 0 && running(worker->runtime)) {
        if (head != start)
            rc = save_history(store, head, error);
        if (rc == 0)
            *through = head;
    }
    return rc;
}

static int reconcile_mail(Worker *worker, Store *store, MailWatch *watch, enum MailSource source,
                          BridgeError *error)
{
    int rc = scan_mail(worker, store, source, 0, NULL, error);
    if (rc == 0)
        watch->reconcile_at = monotonic() + MAIL_RECONCILE_INTERVAL;
    return rc;
}

static int sync_mail(Worker *worker, Store *store, MailWatch *watch, uint64_t *through,
                     int *watch_live, BridgeError *error)
{
    if (prepare_scope(worker, store, watch, error))
        return -1;
    if (worker->runtime->sender_only) {
        /* A sender query has no history watermark. Notifications only wake this overlapping
           search. Replay the same sender from the durable start to cover late search indexing. */
        if (check_mail(worker, error))
            return -1;
        if (worker->runtime->subscriber && monotonic() >= watch->renew_at) {
            uint64_t ignored = 0;
            renew_watch(worker, watch, &ignored);
        }
        if (monotonic() >= watch->reconcile_at)
            return reconcile_mail(worker, store, watch, MAIL_SENDER_BACKFILL, error);
        return scan_mail(worker, store, MAIL_SEARCH, 0, NULL, error);
    }
    if (!worker->runtime->subscriber)
        return reconcile_mail(worker, store, watch, MAIL_SEARCH, error);
    if (check_mail(worker, error))
        return -1;
    uint64_t anchor = 0;
    if (monotonic() >= watch->renew_at)
        renew_watch(worker, watch, &anchor);
    if (!watch->registered || monotonic() < watch->history_retry)
        return reconcile_mail(worker, store, watch, MAIL_SEARCH, error);
    char *saved = NULL;
    if (store_get(store, "gmail_history_id", &saved))
        return bridge_error(error, "SQLite", 0, 0, "无法读取 Gmail 历史游标");
    uint64_t start = gmail_history_id(saved);
    free(saved);
    int rc = start ? advance_history(worker, store, start, through, error) : -1;
    if (!start || (rc && error->remote_code == BRIDGE_HISTORY_EXPIRED)) {
        /* Enumerate the mailbox itself before installing a new history anchor. Sender search can lag. */
        if (!anchor && renew_watch(worker, watch, &anchor))
            return reconcile_mail(worker, store, watch, MAIL_SEARCH, error);
        if (reconcile_mail(worker, store, watch, MAIL_MAILBOX, error))
            return -1;
        if (!running(worker->runtime))
            return 0;
        if (save_history(store, anchor, error))
            return -1;
        rc = advance_history(worker, store, anchor, through, error);
    }
    if (rc) {
        if (error->remote_code == BRIDGE_RATE_LIMITED)
            return -1;
        log_error(worker->runtime, error);
        watch->history_retry = monotonic() + watch->history_delay;
        watch->history_delay = backoff(watch->history_delay);
        return reconcile_mail(worker, store, watch, MAIL_SEARCH, error);
    }
    watch->history_delay = 2;
    *watch_live = 1;
    return monotonic() >= watch->reconcile_at ? reconcile_mail(worker, store, watch, MAIL_SEARCH, error) : 0;
}

static void collect_replies(Worker *worker, Store *store)
{
    Runtime *runtime = worker->runtime;
    MailWatch watch = {.renew_delay = 2, .history_delay = 2};
    unsigned delay = 2;
    while (running(runtime)) {
        uint64_t generation, through = 0;
        uint64_t observed = observe_mail(runtime, &generation);
        double started = monotonic();
        int watch_live = 0;
        worker->primary_available = 1;
        BridgeError error = {0};
        if (sync_mail(worker, store, &watch, &through, &watch_live, &error) == 0) {
            delay = 2;
            if ((watch_live || runtime->sender_only) && running(runtime))
                confirm_notice(runtime, through, generation);
            double now = monotonic();
            double deadline = started + next_mail_interval(runtime, watch_live);
            if (runtime->subscriber && watch.renew_at < deadline)
                deadline = watch.renew_at;
            if (watch_live && watch.reconcile_at < deadline)
                deadline = watch.reconcile_at;
            if (watch.history_retry > now && watch.history_retry < deadline)
                deadline = watch.history_retry;
            wait_for_work(runtime, COLLECT, observed, deadline);
        } else {
            log_error(runtime, &error);
            wait_for_work(runtime, JOB_COUNT, 0, retry_deadline(delay, mail_retry_at(worker)));
            delay = backoff(delay);
        }
    }
}

typedef struct {
    Worker *worker;
    Store *store;
} MailboxCollection;

static int accept_mailbox_reply(void *context, const char *id, const char *key,
                                 int64_t received_ms, BridgeError *error)
{
    MailboxCollection *collection = context;
    Worker *worker = collection->worker;
    if (!running(worker->runtime))
        return bridge_error(error, "IMAP", 0, 0, "stopped before committing received mail");
    int seen = 0;
    if (store_reply_seen(collection->store, key, &seen) < 0)
        return bridge_error(error, "SQLite", 0, 0, "cannot read received message key");
    Reply reply = {0};
    bytes_use_fixed(&reply.text, worker->text, sizeof worker->text);
    int result = seen ? 0 : read_mail_reply(worker, id, &reply, error);
    if (result < 0 && error->remote_code == BRIDGE_SOURCE_UNAVAILABLE)
        result = 0;
    reply.received_ms = received_ms;
    if (result == 0)
        result = queue_reply(worker, collection->store, id, key, &reply, error);
    reply_clear(&reply);
    return result;
}

static double mailbox_interval(Runtime *runtime)
{
    pthread_mutex_lock(&runtime->mutex);
    double interval = runtime->pull_live ? MAIL_RECONCILE_INTERVAL :
                      monotonic() < runtime->active_until ? MAIL_ACTIVE_INTERVAL : MAIL_IDLE_INTERVAL;
    pthread_mutex_unlock(&runtime->mutex);
    return interval;
}

static void collect_mailbox(Worker *worker, Store *store)
{
    Runtime *runtime = worker->runtime;
    MailboxCollection collection = {worker, store};
    unsigned delay = 2;
    while (running(runtime)) {
        uint64_t observed = revision(runtime, COLLECT);
        BridgeError error = {0};
        int64_t begin_ms = 0;
        double since = 0;
        char *saved = NULL, *next = NULL;
        int result = read_cursor(store, &begin_ms, &since);
        if (result == 0)
            result = store_get(store, "imap_cursor", &saved);
        if (result < 0)
            bridge_error(&error, "SQLite", 0, 0, "cannot read IMAP checkpoint");
        if (result == 0)
            result = release_stages(worker, store, &error);
        if (result == 0)
            result = check_mail(worker, &error);
        if (result == 0)
            result = mailbox_scan(worker->mailbox, saved, begin_ms, accept_mailbox_reply,
                                  &collection, &next, &error);
        if (result == 0 && running(runtime) && next && (!saved || strcmp(saved, next)) &&
            store_set(store, "imap_cursor", next) < 0)
            result = bridge_error(&error, "SQLite", 0, 0, "cannot save IMAP checkpoint");
        free(saved);
        free(next);
        cleanup_staged(worker, store);
        if (result == 0) {
            delay = 2;
            wait_for_work(runtime, COLLECT, observed, monotonic() + mailbox_interval(runtime));
        } else {
            log_error(runtime, &error);
            wait_for_work(runtime, COLLECT, observed, retry_deadline(delay, mail_retry_at(worker)));
            delay = backoff(delay);
        }
    }
}

static void notice_internet_mail(void *context)
{
    Worker *worker = context;
    Runtime *runtime = worker->runtime;
    pthread_mutex_lock(&runtime->mutex);
    runtime->pull_live = 1;
    pthread_mutex_unlock(&runtime->mutex);
    wake_jobs(runtime, 1u << COLLECT, 0, 0);
}

static void listen_mailbox(Worker *worker)
{
    Runtime *runtime = worker->runtime;
    mailbox_on_notice(worker->mailbox, notice_internet_mail, worker);
    unsigned delay = 2;
    while (running(runtime)) {
        uint64_t observed = revision(runtime, LISTEN);
        BridgeError error = {0};
        int result = mailbox_idle(worker->mailbox, 1500, &error);
        pthread_mutex_lock(&runtime->mutex);
        runtime->pull_live = result == 0;
        pthread_mutex_unlock(&runtime->mutex);
        if (result != 0)
            wake_jobs(runtime, 1u << COLLECT, 0, 0);
        if (result == 0) {
            delay = 2;
        } else if (result > 0) {
            wait_for_work(runtime, LISTEN, observed, monotonic() + MAIL_RECONCILE_INTERVAL);
        } else {
            log_error(runtime, &error);
            wait_for_work(runtime, LISTEN, observed, retry_deadline(delay, mail_retry_at(worker)));
            delay = backoff(delay);
        }
    }
}

static int media_item(Worker *worker, Store *store, const Delivery *pending,
                      Spool **source, json_object **item, BridgeError *error)
{
    if (pending->prepared) {
        *item = json_parse(pending->prepared, strlen(pending->prepared));
        if (*item)
            return 0;
    }
    if (!pending->gmail_id)
        return bridge_error(error, "Gmail", 0, 0, "附件缺少来源邮件");
    *source = open_reply_source(worker, pending->client_id, SIZE_MAX, error);
    if (!*source)
        return -1;
    int result = 0;
    if (!spool_is_ready(*source)) {
        Reply reply = {0};
        result = check_mail(worker, error);
        if (result == 0)
            result = read_mail_reply(worker, pending->gmail_id, &reply, error);
        if (result == 0) {
            const Attachment *file = pending->position < reply.count ? &reply.files[pending->position] : NULL;
            if (!file || !file->name || strcmp(file->name, pending->filename)) {
                result = bridge_error(error, "Gmail", 0, 0, "原邮件中的附件无法匹配");
            } else if (file->size_known && spool_expect(*source, file->size, error) < 0) {
                result = -1;
            } else {
                result = fetch_mail_file(worker, pending->gmail_id, file, *source, error);
            }
        }
        reply_clear(&reply);
    }
    uint8_t digest[16];
    if (result == 0)
        result = spool_md5(*source, digest, error);
    if (result == 0)
        result = wechat_prepare_stream(worker->wechat, pending->filename, spool_length(*source), digest,
                                      spool_http_read, *source, item, error);
    if (result == 0 && store_save_upload(store, pending->sequence, *item) < 0)
        result = bridge_error(error, "SQLite", 0, 0, "无法记录微信附件上传回执");
    return result;
}

static int send_delivery(Worker *worker, Store *store, const Context *context,
                         const Delivery *pending, Spool **source, int *sending, BridgeError *error)
{
    if (!pending->filename) {
        *sending = 1;
        return wechat_send_text(worker->wechat, context->token, pending->client_id, pending->text, error);
    }
    json_object *item = NULL;
    int result = media_item(worker, store, pending, source, &item, error);
    if (result == 0) {
        *sending = 1;
        result = wechat_send_item(worker->wechat, context->token, pending->client_id, item, error);
    }
    json_object_put(item);
    return result;
}

static int retry_delivery(Worker *worker, Store *store, Context *context, const Delivery *pending,
                          int sending, const BridgeError *error, char **blocked, double *due)
{
    log_error(worker->runtime, error);
    if (error->remote_code == -3 && sending) {
        if (!pending->filename) {
            free(*blocked);
            *blocked = context->source;
            context->source = NULL;
            *due = INFINITY;
            return 0;
        }
        return store_reject_context(store, pending->sequence, context->source);
    }
    if (error->remote_code == -14) {
        wait_for_work(worker->runtime, JOB_COUNT, 0, monotonic() + 3600);
        return 0;
    }
    return store_retry_delivery(store, pending->sequence, retry_at(pending->attempts), pending->attempts + 1);
}

static void send_replies(Worker *worker, Store *store)
{
    Runtime *runtime = worker->runtime;
    char *blocked = NULL;
    while (running(runtime)) {
        uint64_t observed = revision(runtime, DELIVER);
        Context context = {0};
        Delivery pending = {0};
        bytes_use_fixed(&pending.text_buffer, worker->text, sizeof worker->text);
        double due = INFINITY;
        int rc = store_context(store, &context);
        if (rc == 0 && context.token && wall() - context.created < REPLY_WINDOW &&
            (!blocked || strcmp(blocked, context.source))) {
            rc = store_next_delivery(store, wall(), context.source, &pending, &due);
        }
        if (rc == 0 && pending.client_id) {
            BridgeError error = {0};
            Spool *source = NULL;
            int sending = 0;
            int settled = 0;
            if (send_delivery(worker, store, &context, &pending, &source, &sending, &error) == 0) {
                rc = pending.filename ? store_attachment_done(store, pending.sequence)
                                      : store_delivery_done(store, pending.sequence);
                settled = rc == 0;
            } else if (pending.filename && !sending && error.remote_code == BRIDGE_SOURCE_UNAVAILABLE) {
                log_error(runtime, &error);
                rc = store_attachment_done(store, pending.sequence);
                settled = rc == 0;
            } else {
                rc = retry_delivery(worker, store, &context, &pending, sending, &error, &blocked, &due);
            }
            if (!settled && spool_keep(source, &error) < 0)
                log_error(runtime, &error);
            spool_close(source);
            if (settled && (pending.filename || worker->mailbox))
                cleanup_staged(worker, store);
        }
        int idle = !pending.client_id || !isfinite(due);
        delivery_clear(&pending);
        context_clear(&context);
        if (rc < 0) {
            log_store(runtime, store);
            wait_for_work(runtime, DELIVER, observed, monotonic() + 2);
        } else if (idle) {
            wait_for_work(runtime, DELIVER, observed, on_wall(due));
        }
    }
    free(blocked);
}

static void *work(void *argument)
{
    Worker *worker = argument;
    if (worker->job == LISTEN) {
        if (worker->mailbox)
            listen_mailbox(worker);
        else
            listen_mail(worker->runtime);
        return NULL;
    }
    Store store = {0};
    if (store_open(&store, worker->runtime->database) < 0) {
        log_store(worker->runtime, &store);
        atomic_store_explicit(&worker->runtime->failed, 1, memory_order_relaxed);
        kill(getpid(), SIGTERM);
        return NULL;
    }
    switch (worker->job) {
    case RECEIVE: receive_wechat(worker, &store); break;
    case SUBMIT: submit_tasks(worker, &store); break;
    case COLLECT:
        if (worker->mailbox)
            collect_mailbox(worker, &store);
        else
            collect_replies(worker, &store);
        break;
    case DELIVER: send_replies(worker, &store); break;
    default: break;
    }
    store_close(&store);
    return NULL;
}

static int init_sync(Runtime *runtime)
{
    if (pthread_mutex_init(&runtime->mutex, NULL) != 0)
        return -1;
    pthread_condattr_t attributes;
    if (pthread_condattr_init(&attributes) != 0) {
        pthread_mutex_destroy(&runtime->mutex);
        return -1;
    }
    int rc = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (rc == 0)
        rc = pthread_cond_init(&runtime->wake, &attributes);
    pthread_condattr_destroy(&attributes);
    if (rc != 0)
        pthread_mutex_destroy(&runtime->mutex);
    return rc == 0 ? 0 : -1;
}

static int run(Runtime *runtime, Worker workers[JOB_COUNT])
{
    if (init_sync(runtime) < 0)
        return -1;
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGUSR1);
    int status = pthread_sigmask(SIG_BLOCK, &signals, NULL);
    size_t count = 0;
    pthread_t threads[JOB_COUNT];
    size_t jobs = runtime->subscriber || runtime->standard_mail ? JOB_COUNT : LISTEN;
    while (status == 0 && count < jobs) {
        status = pthread_create(&threads[count], NULL, work, &workers[count]);
        if (status == 0)
            ++count;
    }
    if (status == 0) {
        const char *mode = runtime->standard_mail ? "IMAP IDLE 正在连接" :
                           runtime->subscriber ? "Gmail Pub/Sub 正在连接" : "Gmail 定时查收";
        fprintf(stderr, "INFO 微信与 Dotmail 转发服务已启动，%s\n", mode);
        int signal = 0;
        while ((status = sigwait(&signals, &signal)) == 0 && signal == SIGUSR1)
            wake_jobs(runtime, 1u << COLLECT, 0, 0);
    }

    atomic_store_explicit(&runtime->stopped, 1, memory_order_relaxed);
    http_interrupt();
    for (size_t i = 0; i < JOB_COUNT; i++) {
        if (workers[i].mailbox)
            mailbox_interrupt(workers[i].mailbox);
    }
    wake_jobs(runtime, 0, 0, 0);
    for (size_t i = 0; i < count; i++)
        pthread_join(threads[i], NULL);
    pthread_cond_destroy(&runtime->wake);
    pthread_mutex_destroy(&runtime->mutex);
    return status == 0 && !atomic_load_explicit(&runtime->failed, memory_order_relaxed) ? 0 : -1;
}

static char *path_in(const char *directory, const char *file)
{
    size_t first = strlen(directory), second = strlen(file);
    if (first > SIZE_MAX - 2 || second > SIZE_MAX - first - 2)
        return NULL;
    char *path = malloc(first + second + 2);
    if (!path)
        return NULL;
    memcpy(path, directory, first);
    path[first] = '/';
    memcpy(path + first + 1, file, second + 1);
    return path;
}

static json_object *read_config(const char *directory, const char *name, int *missing)
{
    char *filename = path_in(directory, name);
    FILE *file = filename ? fopen(filename, "rb") : NULL;
    if (missing)
        *missing = filename && !file && errno == ENOENT;
    free(filename);
    if (!file)
        return NULL;
    uint8_t buffer[4096];
    Bytes bytes = {0};
    json_object *object = NULL;
    for (;;) {
        size_t count = fread(buffer, 1, sizeof buffer, file);
        if ((count && bytes_append(&bytes, buffer, count) < 0) || ferror(file))
            break;
        if (feof(file)) {
            object = json_parse(bytes.data, bytes.len);
            break;
        }
    }
    fclose(file);
    bytes_clear(&bytes);
    if (!json_object_is_type(object, json_type_object)) {
        json_object_put(object);
        object = NULL;
    }
    return object;
}

static int resolve_config_path(json_object *config, const char *name, const char *directory,
                                 const char *fallback, BridgeError *error)
{
    json_object *value = json_field(config, name);
    if (!value && !fallback)
        return 0;
    const char *path = value ? json_string(config, name) : fallback;
    if (!path || !*path || (value && strlen(path) != (size_t)json_object_get_string_len(value)))
        return bridge_error(error, "邮箱配置", 0, 0, "invalid private file path");
    if (*path == '/')
        return 0;
    char *absolute = path_in(directory, path);
    json_object *resolved = absolute ? json_object_new_string(absolute) : NULL;
    free(absolute);
    if (!resolved)
        return bridge_error(error, "内存", 0, 0, "cannot resolve private file path");
    return json_object_object_add(config, name, resolved) == 0 ? 0 :
           bridge_error(error, "内存", 0, 0, "cannot save private file path");
}

static int prepare_mail_config(json_object *config, const char *directory, BridgeError *error)
{
    if (resolve_config_path(config, "ca_file", directory, NULL, error) < 0)
        return -1;
    json_object *oauth = json_field(config, "oauth2");
    if (oauth && !json_object_is_type(oauth, json_type_object))
        return bridge_error(error, "邮箱配置", 0, 0, "invalid OAuth configuration");
    json_object *ca = json_field(config, "ca_file");
    if (oauth && ca && json_object_object_add(oauth, "ca_file", json_object_get(ca)) < 0)
        return bridge_error(error, "内存", 0, 0, "cannot retain OAuth trust store");
    return oauth ? resolve_config_path(oauth, "token_file", directory, "mail-oauth2.json", error) : 0;
}

static int open_lock(const char *directory)
{
    char *filename = path_in(directory, "bridge.lock");
    int fd = filename ? open(filename, O_RDWR | O_CREAT | O_CLOEXEC, 0600) : -1;
    free(filename);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) < 0) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static int open_spools(const char *directory, const char *binding, Worker workers[JOB_COUNT], BridgeError *error)
{
    char name[38];
    snprintf(name, sizeof name, "attachments-%.24s", binding);
    char *path = path_in(directory, name);
    if (!path || (mkdir(path, 0700) < 0 && errno != EEXIST)) {
        free(path);
        return bridge_error(error, "附件暂存", 0, 0, "无法建立私有附件目录");
    }
    int rc = 0;
    for (size_t i = 0; i < JOB_COUNT; i++) {
        if ((!workers[i].gmail && !workers[i].mailbox) || workers[i].job == LISTEN)
            continue;
        workers[i].spool = spool_pool_open(path, error);
        if (!workers[i].spool) {
            rc = -1;
            break;
        }
        if (workers[i].mailbox)
            mailbox_use_spool_pool(workers[i].mailbox, workers[i].spool);
        else
            gmail_use_spool_pool(workers[i].gmail, workers[i].spool);
    }
    free(path);
    return rc;
}

static int open_workers(Runtime *runtime, Worker workers[JOB_COUNT], json_object *mail,
                        json_object *wechat, BridgeError *error)
{
    json_object *sender = NULL;
    if (!runtime->standard_mail && json_object_object_get_ex(mail, "sender_only", &sender)) {
        if (!json_object_is_type(sender, json_type_boolean))
            return bridge_error(error, "Gmail", 0, 0, "invalid sender_only");
        runtime->sender_only = json_object_get_boolean(sender);
    }
    json_object *quota = NULL;
    runtime->quota_limit = QUOTA_PER_MINUTE;
    if (!runtime->standard_mail && json_object_object_get_ex(mail, "quota_per_minute", &quota)) {
        if (!json_object_is_type(quota, json_type_int) || json_object_get_int64(quota) <= 0)
            return bridge_error(error, "Gmail", 0, 0, "invalid quota_per_minute");
        runtime->quota_limit = json_object_get_uint64(quota);
    }
    workers[LISTEN].runtime = runtime;
    workers[LISTEN].job = LISTEN;
    unsigned jobs = runtime->standard_mail ? JOB_COUNT : LISTEN;
    for (unsigned job = 0; job < jobs; job++) {
        Worker *worker = &workers[job];
        worker->runtime = runtime;
        worker->job = (enum Job)job;
        if (job != RECEIVE) {
            if (runtime->standard_mail) {
                worker->mailbox = mailbox_open(mail, error);
                if (!worker->mailbox)
                    return -1;
                mailbox_before_submit(worker->mailbox, before_submit, worker);
                mailbox_while_running(worker->mailbox, mailbox_running, runtime);
                if (job == SUBMIT) {
                    runtime->submit_mailbox = worker->mailbox;
                    mailbox_while_warming(worker->mailbox, continue_mail_warming, worker);
                }
            } else {
                worker->gmail = gmail_open(mail, error);
                if (!worker->gmail)
                    return -1;
                gmail_use_quota(worker->gmail, before_request, worker);
            }
        }
        if (job != COLLECT && job != LISTEN) {
            worker->wechat = wechat_open(wechat, error);
            if (!worker->wechat)
                return -1;
        }
    }
    return 0;
}

static int bridge(const char *directory)
{
    Runtime runtime = {0};
    Worker workers[JOB_COUNT] = {0};
    TlsCache cache = {0};
    BridgeError error = {0};
    Store store = {0};
    char *database = NULL;
    int fd = open_lock(directory), result = -1;
    if (fd < 0) {
        bridge_error(&error, "数据目录", 0, 0, "无法锁定桥接状态");
        log_error(&runtime, &error);
        return -1;
    }

    int missing_mail = 0;
    json_object *mail_config = read_config(directory, "mail.json", &missing_mail);
    runtime.standard_mail = !missing_mail;
    if (missing_mail)
        mail_config = read_config(directory, "gmail.json", NULL);
    json_object *wechat_config = read_config(directory, "wechat.json", NULL);
    if (!mail_config || !wechat_config) {
        bridge_error(&error, "授权", 0, 0, "无法读取邮箱或微信授权文件");
        goto done;
    }
    if (runtime.standard_mail && prepare_mail_config(mail_config, directory, &error) < 0)
        goto done;
    if (open_workers(&runtime, workers, mail_config, wechat_config, &error) < 0)
        goto done;
    open_cache(&cache);
    for (size_t i = 0; i < JOB_COUNT; i++) {
        if (workers[i].gmail)
            gmail_use_tls_cache(workers[i].gmail, cache.handle);
        if (workers[i].mailbox)
            mailbox_use_tls_cache(workers[i].mailbox, cache.handle);
    }

    Gmail *gmail = workers[SUBMIT].gmail;
    if (!runtime.standard_mail) {
        int missing = 0;
        json_object *key = read_config(directory, "pubsub.json", &missing);
        if (!missing) {
            BridgeError setup_error = {0};
            runtime.subscriber = pubsub_open(key, gmail_account(gmail), cache.handle, &setup_error);
            if (!runtime.subscriber)
                log_error(&runtime, &setup_error);
        }
        json_object_put(key);
    }
    WeChat *wechat = workers[RECEIVE].wechat;
    char binding[65], transport[65], db_name[46];
    const char *account = runtime.standard_mail ? mailbox_identity(workers[SUBMIT].mailbox) : gmail_account(gmail);
    const char *dotmail = runtime.standard_mail ? mailbox_dotmail(workers[SUBMIT].mailbox) : gmail_dotmail(gmail);
    if (store_binding(account, dotmail, wechat_owner(wechat), binding) < 0 ||
        store_transport(wechat, transport) < 0) {
        bridge_error(&error, "授权", 0, 0, "无法计算账号绑定标识");
        goto done;
    }
    snprintf(db_name, sizeof db_name, "bridge-%.24s.sqlite3", binding);
    database = path_in(directory, db_name);
    int64_t started_ms = unix_ms();
    if (!database || store_open(&store, database) < 0 ||
        store_initialize(&store, transport, started_ms) < 0 || store_release_stages(&store) < 0 ||
        restore_mail_window(&runtime, &store) < 0 ||
        (!runtime.standard_mail && restore_scope(&workers[COLLECT], &store, started_ms) < 0)) {
        log_store(&runtime, &store);
        goto done;
    }
    if (open_spools(directory, binding, workers, &error) < 0)
        goto done;
    cleanup_staged(&workers[SUBMIT], &store);
    store_close(&store);
    runtime.database = database;
    result = run(&runtime, workers);
done:
    if (error.service)
        log_error(&runtime, &error);
    for (size_t i = 0; i < JOB_COUNT; i++) {
        if (workers[i].gmail)
            gmail_close(workers[i].gmail);
        if (workers[i].mailbox)
            mailbox_close(workers[i].mailbox);
        if (workers[i].wechat)
            wechat_close(workers[i].wechat);
        spool_pool_close(workers[i].spool);
    }
    pubsub_close(runtime.subscriber);
    close_cache(&cache);
    json_object_put(mail_config);
    json_object_put(wechat_config);
    store_close(&store);
    free(database);
    close(fd);
    return result;
}

static int smtp_recovery(const char *directory, const char *task, int confirmed)
{
    Runtime runtime = {0};
    Store store = {0};
    BridgeError error = {0};
    Mailbox *mailbox = NULL;
    WeChat *wechat = NULL;
    SpoolPool *spool = NULL;
    char *database = NULL, *spool_path = NULL;
    json_object *tasks = NULL;
    Bytes identifier = {0};
    int fd = open_lock(directory), result = -1;
    json_object *mail_config = NULL, *wechat_config = NULL;
    if (fd < 0) {
        bridge_error(&error, "数据目录", 0, 0, "stop the bridge service before resolving SMTP tasks");
        goto done;
    }
    mail_config = read_config(directory, "mail.json", NULL);
    wechat_config = read_config(directory, "wechat.json", NULL);
    if (!mail_config || !wechat_config) {
        bridge_error(&error, "邮箱配置", 0, 0, "cannot load the IMAP/SMTP account and WeChat binding");
        goto done;
    }
    if (prepare_mail_config(mail_config, directory, &error) < 0)
        goto done;
    mailbox = mailbox_open(mail_config, &error);
    wechat = wechat_open(wechat_config, &error);
    if (!mailbox || !wechat)
        goto done;
    char binding[65], name[46];
    if (store_binding(mailbox_identity(mailbox), mailbox_dotmail(mailbox), wechat_owner(wechat), binding) < 0) {
        bridge_error(&error, "邮箱配置", 0, 0, "cannot identify the account state");
        goto done;
    }
    snprintf(name, sizeof name, "bridge-%.24s.sqlite3", binding);
    database = path_in(directory, name);
    if (!database || sqlite3_open_v2(database, &store.db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK ||
        sqlite3_busy_timeout(store.db, 15000) != SQLITE_OK) {
        bridge_error(&error, "SQLite", 0, 0, "cannot open the existing account state");
        goto done;
    }
    if (!task) {
        if (store_smtp_unknown(&store, &tasks) < 0) {
            log_store(&runtime, &store);
            goto done;
        }
        for (size_t i = 0; i < json_object_array_length(tasks); i++) {
            json_object *entry = json_object_array_get_idx(tasks, i);
            bytes_clear(&identifier);
            if (mail_message_identifier(mailbox_account(mailbox), json_string(entry, "id"), &identifier) < 0) {
                bridge_error(&error, "SMTP", 0, 0, "cannot derive the recorded task Message-ID");
                goto done;
            }
            json_object *message_id = json_object_new_string((const char *)identifier.data);
            json_object *status = json_object_new_string("unknown");
            if (!message_id || !status) {
                json_object_put(message_id);
                json_object_put(status);
                bridge_error(&error, "内存", 0, 0, "cannot display SMTP task state");
                goto done;
            }
            int added = json_object_object_add(entry, "message_id", message_id);
            if (added)
                json_object_put(message_id);
            int labelled = json_object_object_add(entry, "status", status);
            if (labelled)
                json_object_put(status);
            if (added || labelled) {
                bridge_error(&error, "内存", 0, 0, "cannot display SMTP task state");
                goto done;
            }
        }
        const char *display = json_object_to_json_string_ext(tasks, JSON_C_TO_STRING_PRETTY);
        if (!display) {
            bridge_error(&error, "内存", 0, 0, "cannot display SMTP task state");
            goto done;
        }
        puts(display);
        result = 0;
        goto done;
    }
    if (confirmed) {
        if (mail_message_identifier(mailbox_account(mailbox), task, &identifier) < 0) {
            bridge_error(&error, "SMTP", 0, 0, "cannot derive task Message-ID");
            goto done;
        }
        snprintf(name, sizeof name, "attachments-%.24s", binding);
        spool_path = path_in(directory, name);
        if (!spool_path || (mkdir(spool_path, 0700) < 0 && errno != EEXIST)) {
            bridge_error(&error, "附件暂存", 0, 0, "cannot open account attachment storage");
            goto done;
        }
        spool = spool_pool_open(spool_path, &error);
        if (!spool)
            goto done;
    }
    result = store_smtp_resolve(&store, task, confirmed ? (const char *)identifier.data : NULL);
    if (result > 0) {
        result = bridge_error(&error, "SMTP", 0, 0, "task is not awaiting SMTP confirmation");
    } else if (result < 0) {
        log_store(&runtime, &store);
    } else {
        if (spool && drain_cleanup(&store, spool, &error) < 0)
            log_error(&runtime, &error);
        puts(confirmed ? "SMTP task confirmed sent" : "SMTP task queued for retry");
    }
done:
    if (result < 0 && error.service)
        log_error(&runtime, &error);
    json_object_put(tasks);
    json_object_put(mail_config);
    json_object_put(wechat_config);
    bytes_clear(&identifier);
    spool_pool_close(spool);
    mailbox_close(mailbox);
    wechat_close(wechat);
    store_close(&store);
    free(database);
    free(spool_path);
    if (fd >= 0)
        close(fd);
    return result;
}

static void usage(FILE *output)
{
    fputs("用法 wechat-dots-bridge --data-dir PATH [run]\n"
          "     wechat-dots-bridge --data-dir PATH pending-smtp\n"
          "     wechat-dots-bridge --data-dir PATH resolve-smtp TASK sent|retry\n", output);
}

int main(int argc, char **argv)
{
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(stdout);
        return 0;
    }
    int run_mode = argc == 3 || (argc == 4 && !strcmp(argv[3], "run"));
    int list_mode = argc == 4 && !strcmp(argv[3], "pending-smtp");
    int resolve_mode = argc == 6 && !strcmp(argv[3], "resolve-smtp") && *argv[4] &&
                       (!strcmp(argv[5], "sent") || !strcmp(argv[5], "retry"));
    if ((!run_mode && !list_mode && !resolve_mode) || strcmp(argv[1], "--data-dir") || !*argv[2]) {
        usage(stderr);
        return 2;
    }
    umask(0077);
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        fputs("ERROR 无法初始化 libcurl\n", stderr);
        return 1;
    }
    int result = run_mode ? bridge(argv[2]) :
                 smtp_recovery(argv[2], resolve_mode ? argv[4] : NULL,
                                resolve_mode && !strcmp(argv[5], "sent"));
    curl_global_cleanup();
    return result ? 1 : 0;
}
