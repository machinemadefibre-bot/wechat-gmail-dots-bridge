#include "store.h"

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

enum Job { RECEIVE, SUBMIT, COLLECT, DELIVER, JOB_COUNT };

enum {
    SEARCH_OVERLAP = 3600,
    REPLY_WINDOW = 86400,
    MAIL_ACTIVE_INTERVAL = 2,
    MAIL_IDLE_INTERVAL = 8,
    MAIL_ACTIVE_WINDOW = 120,
    RECHECK_INTERVAL = 12
};

typedef struct {
    /* Account configs are only used on the main thread while opening each provider. */
    const char *database;
    pthread_mutex_t mutex;
    pthread_cond_t wake;
    atomic_int stopped;
    atomic_int failed;
    uint64_t revision[JOB_COUNT];
    double active_until;
} Runtime;

typedef struct {
    Runtime *runtime;
    enum Job job;
    Gmail *gmail;
    WeChat *wechat;
    SpoolPool *spool;
    uint8_t text[BRIDGE_TEXT_CAPACITY + 1];
    int gmail_checked;
    int stages_pending;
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

static void wake_jobs(Runtime *runtime, unsigned jobs, int active_mail)
{
    pthread_mutex_lock(&runtime->mutex);
    for (unsigned job = 0; job < JOB_COUNT; job++) {
        if (jobs & (1u << job))
            runtime->revision[job]++;
    }
    if (active_mail)
        runtime->active_until = monotonic() + MAIL_ACTIVE_WINDOW;
    pthread_cond_broadcast(&runtime->wake);
    pthread_mutex_unlock(&runtime->mutex);
}

static double next_mail_interval(Runtime *runtime)
{
    pthread_mutex_lock(&runtime->mutex);
    double interval = monotonic() < runtime->active_until ? MAIL_ACTIVE_INTERVAL : MAIL_IDLE_INTERVAL;
    pthread_mutex_unlock(&runtime->mutex);
    return interval;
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

static double retry_at(unsigned attempts)
{
    unsigned delay = RECHECK_INTERVAL << (attempts < 9 ? attempts : 9);
    return wall() + (delay < 3600 ? delay : 3600);
}

static int check_gmail(Worker *worker, BridgeError *error)
{
    if (worker->gmail_checked)
        return 0;
    if (gmail_check_account(worker->gmail, error) < 0)
        return -1;
    worker->gmail_checked = 1;
    return 0;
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
        int accepted = 0;
        error = (BridgeError){0};
        int rc = store_get(store, "cursor", &cursor);
        if (rc < 0) {
            log_store(runtime, store);
        } else if (wechat_poll(worker->wechat, cursor ? cursor : "", &response, &error) < 0) {
            log_error(runtime, &error);
            rc = -1;
        } else if ((rc = store_receive(store, worker->wechat, response, wall(), &accepted)) < 0) {
            log_store(runtime, store);
        }
        free(cursor);
        json_object_put(response);
        if (rc == 0) {
            if (accepted)
                wake_jobs(runtime, (1u << SUBMIT) | (1u << DELIVER) | (1u << COLLECT), 0);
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

static int accept_sent(Worker *worker, Store *store, const char *task, const char *message_id)
{
    int result = store_task_finish(store, task, message_id);
    if (result == 0)
        wake_jobs(worker->runtime, 1u << COLLECT, 1);
    return result;
}

static int reconcile_task(Worker *worker, Store *store, const Task *task)
{
    BridgeError error = {0};
    char *sent = NULL;
    if (check_gmail(worker, &error) < 0 || gmail_recover(worker->gmail, task->id, &sent, &error) < 0)
        log_error(worker->runtime, &error);
    int rc = sent ? accept_sent(worker, store, task->id, sent)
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
    if (check_gmail(worker, &error) < 0 || gmail_ensure_token(worker->gmail, &error) < 0 ||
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

    /* Persist the reconciliation state before a request can reach Gmail. */
    result = store_task_pending(store, task->id, 1, wall() + RECHECK_INTERVAL, 0);
    if (result < 0)
        goto done;
    if (gmail_send_staged(worker->gmail, task->id, task->text ? task->text : "", files.files,
                          files.count, &sent, &error) == 0 && sent) {
        result = accept_sent(worker, store, task->id, sent);
        completed = result == 0;
        goto done;
    }
    log_error(worker->runtime, &error);
    long status = error.http_status;
    if (status == 401 || status == 403 || status == 429 ||
        (error.service && !strcmp(error.service, "Gmail MIME")))
        result = store_task_pending(store, task->id, 0, retry_at(task->checks), task->checks + 1);
    else if (status == 400 || status == 404 || status == 413 || status == 422)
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
    double ready = worker->gmail_checked ? (double)gmail_refresh_at(worker->gmail) : 0;
    return earliest > ready ? earliest : ready;
}

static void submit_tasks(Worker *worker, Store *store)
{
    Runtime *runtime = worker->runtime;
    double refresh_retry = 0;
    unsigned delay = 2;
    while (running(runtime)) {
        uint64_t observed = revision(runtime, SUBMIT);
        /* Refresh on the server's token schedule even during an idle conversation. */
        if (monotonic() >= next_refresh(worker, refresh_retry)) {
            BridgeError error = {0};
            if (check_gmail(worker, &error) == 0 && gmail_ensure_token(worker->gmail, &error) == 0) {
                refresh_retry = 0;
                delay = 2;
            } else {
                log_error(runtime, &error);
                refresh_retry = monotonic() + delay;
                delay = backoff(delay);
            }
        }
        Task task = {0};
        bytes_use_fixed(&task.text_buffer, worker->text, sizeof worker->text);
        double due;
        int rc = store_next_task(store, wall(), &task, &due);
        if (rc == 0 && task.id)
            rc = task.unknown ? reconcile_task(worker, store, &task) : submit_task(worker, store, &task);
        int idle = !task.id;
        task_clear(&task);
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

static int collect_page(Worker *worker, Store *store, int64_t begin_ms, json_object *page,
                        MailBatch *batch, BridgeError *error)
{
    json_object *messages = json_field(page, "messages");
    if (!messages)
        return 0;
    if (!json_object_is_type(messages, json_type_array))
        return bridge_error(error, "Gmail", 0, 0, "邮件列表格式无效");
    size_t count = json_object_array_length(messages);
    for (size_t i = 0; i < count && running(worker->runtime); i++) {
        const char *id = json_string(json_object_array_get_idx(messages, i), "id");
        if (!id || !*id)
            continue;
        int seen = 0;
        if (store_reply_seen(store, id, &seen) < 0)
            return bridge_error(error, "SQLite", 0, 0, "无法查询已接收邮件");
        if (seen)
            continue;
        int64_t received = 0;
        if (gmail_metadata(worker->gmail, id, &received, error) < 0)
            return -1;
        if (received > begin_ms && add_mail(batch, id, received) < 0)
            return bridge_error(error, "内存", 0, 0, "无法记录待处理邮件");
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
    wake_jobs(worker->runtime, 1u << DELIVER, 0);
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
        if (!source || gmail_fetch_staged(worker->gmail, id, file, source, &error) < 0)
            log_error(worker->runtime, &error);
        if (spool_keep(source, &error) < 0)
            log_error(worker->runtime, &error);
        spool_close(source);
    }
}

static int queue_reply(Worker *worker, Store *store, const char *id, const Reply *reply, BridgeError *error)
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

    int rc = count ? store_reply_with_stages(store, id, reply, stages, count) : store_reply(store, id, reply);
    if (rc < 0) {
        free(stages);
        return bridge_error(error, "SQLite", 0, 0, "无法保存待发送邮件");
    }
    if (reply->text.len || reply->count)
        wake_jobs(worker->runtime, 1u << DELIVER, 0);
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
        int rc = gmail_read_reply(worker->gmail, mail->id, &reply, error);
        if (rc < 0 && error->remote_code == BRIDGE_SOURCE_UNAVAILABLE)
            rc = 0;
        if (rc == 0)
            rc = queue_reply(worker, store, mail->id, &reply, error);
        reply_clear(&reply);
        if (rc < 0)
            return -1;
    }
    return 0;
}

static int scan_mail(Worker *worker, Store *store, BridgeError *error)
{
    double started = wall(), since = 0;
    int64_t begin_ms = 0;
    if (release_stages(worker, store, error) < 0 || check_gmail(worker, error) < 0)
        return -1;
    if (read_cursor(store, &begin_ms, &since) < 0)
        return bridge_error(error, "SQLite", 0, 0, "邮件游标不可读");
    int width = snprintf(NULL, 0, "from:%s after:%" PRId64, gmail_dotmail(worker->gmail), (int64_t)since);
    char *query = width >= 0 ? malloc((size_t)width + 1) : NULL;
    if (!query)
        return bridge_error(error, "内存", 0, 0, "无法生成邮件查询");
    snprintf(query, (size_t)width + 1, "from:%s after:%" PRId64, gmail_dotmail(worker->gmail), (int64_t)since);

    MailBatch batch = {0};
    char *page_token = NULL;
    int result = 0;
    do {
        if (!running(worker->runtime))
            break;
        json_object *page = NULL;
        result = gmail_list(worker->gmail, query, page_token, &page, error);
        if (result == 0)
            result = collect_page(worker, store, begin_ms, page, &batch, error);
        const char *next = json_string(page, "nextPageToken");
        if (result == 0 && next && *next) {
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
    clear_mail(&batch);
    if (result == 0 && running(worker->runtime) && started - SEARCH_OVERLAP > since) {
        char checkpoint[40];
        snprintf(checkpoint, sizeof checkpoint, "%.3f", started - SEARCH_OVERLAP);
        if (store_set(store, "mail_since", checkpoint) < 0)
            result = bridge_error(error, "SQLite", 0, 0, "无法保存邮件游标");
    }
    return result;
}

static void collect_replies(Worker *worker, Store *store)
{
    Runtime *runtime = worker->runtime;
    unsigned delay = 2;
    while (running(runtime)) {
        uint64_t observed = revision(runtime, COLLECT);
        BridgeError error = {0};
        if (scan_mail(worker, store, &error) == 0) {
            delay = 2;
            wait_for_work(runtime, COLLECT, observed, monotonic() + next_mail_interval(runtime));
        } else {
            log_error(runtime, &error);
            wait_for_work(runtime, JOB_COUNT, 0, monotonic() + delay);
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
        result = check_gmail(worker, error);
        if (result == 0)
            result = gmail_read_reply(worker->gmail, pending->gmail_id, &reply, error);
        if (result == 0) {
            const Attachment *file = pending->position < reply.count ? &reply.files[pending->position] : NULL;
            if (!file || !file->name || strcmp(file->name, pending->filename)) {
                result = bridge_error(error, "Gmail", 0, 0, "原邮件中的附件无法匹配");
            } else if (file->size_known && spool_expect(*source, file->size, error) < 0) {
                result = -1;
            } else {
                result = gmail_fetch_staged(worker->gmail, pending->gmail_id, file, *source, error);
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
            if (settled && pending.filename)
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
    case COLLECT: collect_replies(worker, &store); break;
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
    while (status == 0 && count < JOB_COUNT) {
        status = pthread_create(&threads[count], NULL, work, &workers[count]);
        if (status == 0)
            ++count;
    }
    if (status == 0) {
        fprintf(stderr, "INFO 微信与 Dotmail 转发服务已启动\n");
        int signal = 0;
        while ((status = sigwait(&signals, &signal)) == 0 && signal == SIGUSR1)
            wake_jobs(runtime, 1u << COLLECT, 1);
    }

    atomic_store_explicit(&runtime->stopped, 1, memory_order_relaxed);
    http_interrupt();
    wake_jobs(runtime, 0, 0);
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

static json_object *read_config(const char *directory, const char *name)
{
    char *filename = path_in(directory, name);
    FILE *file = filename ? fopen(filename, "rb") : NULL;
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
        if (!workers[i].gmail)
            continue;
        workers[i].spool = spool_pool_open(path, error);
        if (!workers[i].spool) {
            rc = -1;
            break;
        }
        gmail_use_spool_pool(workers[i].gmail, workers[i].spool);
    }
    free(path);
    return rc;
}

static int open_workers(Runtime *runtime, Worker workers[JOB_COUNT], json_object *mail,
                        json_object *wechat, BridgeError *error)
{
    for (unsigned job = 0; job < JOB_COUNT; job++) {
        Worker *worker = &workers[job];
        worker->runtime = runtime;
        worker->job = (enum Job)job;
        if (job != RECEIVE) {
            worker->gmail = gmail_open(mail, error);
            if (!worker->gmail)
                return -1;
        }
        if (job != COLLECT) {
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

    json_object *mail_config = read_config(directory, "gmail.json");
    json_object *wechat_config = read_config(directory, "wechat.json");
    if (!mail_config || !wechat_config) {
        bridge_error(&error, "授权", 0, 0, "无法读取 Gmail 或微信授权文件");
        goto done;
    }
    if (open_workers(&runtime, workers, mail_config, wechat_config, &error) < 0)
        goto done;
    open_cache(&cache);
    for (size_t i = 0; i < JOB_COUNT; i++) {
        if (workers[i].gmail)
            gmail_use_tls_cache(workers[i].gmail, cache.handle);
    }

    Gmail *gmail = workers[SUBMIT].gmail;
    WeChat *wechat = workers[RECEIVE].wechat;
    char binding[65], transport[65], db_name[46];
    if (store_binding(gmail_account(gmail), gmail_dotmail(gmail), wechat_owner(wechat), binding) < 0 ||
        store_transport(wechat, transport) < 0) {
        bridge_error(&error, "授权", 0, 0, "无法计算账号绑定标识");
        goto done;
    }
    snprintf(db_name, sizeof db_name, "bridge-%.24s.sqlite3", binding);
    database = path_in(directory, db_name);
    if (!database || store_open(&store, database) < 0 ||
        store_initialize(&store, transport, unix_ms()) < 0 || store_release_stages(&store) < 0) {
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
        if (workers[i].wechat)
            wechat_close(workers[i].wechat);
        spool_pool_close(workers[i].spool);
    }
    close_cache(&cache);
    json_object_put(mail_config);
    json_object_put(wechat_config);
    store_close(&store);
    free(database);
    close(fd);
    return result;
}

int main(int argc, char **argv)
{
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        puts("用法 wechat-dots-bridge --data-dir PATH [run]");
        return 0;
    }
    if ((argc != 3 && argc != 4) || strcmp(argv[1], "--data-dir") || !*argv[2] ||
        (argc == 4 && strcmp(argv[3], "run"))) {
        fputs("用法 wechat-dots-bridge --data-dir PATH [run]\n", stderr);
        return 2;
    }
    umask(0077);
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        fputs("ERROR 无法初始化 libcurl\n", stderr);
        return 1;
    }
    int result = bridge(argv[2]);
    curl_global_cleanup();
    return result ? 1 : 0;
}
