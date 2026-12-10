#ifndef WECHAT_DOTS_STORE_H
#define WECHAT_DOTS_STORE_H

#include "bridge.h"

#include <sqlite3.h>

typedef struct {
    sqlite3 *db;
} Store;

typedef struct {
    char *id;
    char *text;
    Bytes text_buffer;
    int unknown;
    unsigned checks;
    int64_t attempt_ms;
} Task;

typedef struct {
    char *token;
    char *source;
    double created;
} Context;

typedef struct {
    size_t position;
    char client_id[45];
} OutboxStage;

typedef struct {
    int64_t sequence;
    char *client_id;
    char *text;
    Bytes text_buffer;
    char *gmail_id;
    char *filename;
    size_t position;
    char *prepared;
    unsigned attempts;
} Delivery;

int store_binding(const char *gmail, const char *dotmail, const char *owner, char digest[65]);
int store_transport(const WeChat *wechat, char digest[65]);

int store_open(Store *store, const char *path);
void store_close(Store *store);
int store_initialize(Store *store, const char *transport, int64_t now_ms);
int store_get(Store *store, const char *key, char **value);
int store_set(Store *store, const char *key, const char *value);

int store_receive(Store *store, const WeChat *wechat, json_object *result,
                  double now, int *accepted);
int store_receive_tasks(Store *store, const WeChat *wechat, json_object *result,
                         double now, int *accepted, int *queued);
int store_next_task(Store *store, double now, Task *task, double *next_due);
int store_task_files(Store *store, const char *task, json_object **descriptors);
int store_task_pending(Store *store, const char *task, int unknown, double recheck, unsigned checks);
int store_task_begin(Store *store, const char *task, int64_t attempt_ms, double recheck);
int store_task_finish_at(Store *store, const char *task, const char *gmail_id, int64_t sent_ms);
int store_task_finish(Store *store, const char *task, const char *gmail_id);
int store_task_unavailable(Store *store, const char *task, size_t position);
int store_smtp_unknown(Store *store, json_object **tasks);
int store_smtp_resolve(Store *store, const char *task, const char *sent_id);
void task_clear(Task *task);

int store_reply_seen(Store *store, const char *gmail_id, int *seen);
int store_reply(Store *store, const char *gmail_id, const Reply *reply);
int store_reply_with_stages(Store *store, const char *gmail_id, const Reply *reply,
                            OutboxStage *stages, size_t stage_count);
int store_reply_key(Store *store, const char *key, const char *source_id,
                     const char *source_key, const Reply *reply, OutboxStage *stages,
                     size_t stage_count);
int store_release_stages(Store *store);
int store_context(Store *store, Context *context);
int store_next_delivery(Store *store, double now, const char *source,
                        Delivery *delivery, double *next_due);
int store_save_upload(Store *store, int64_t sequence, const json_object *prepared);
int store_retry_delivery(Store *store, int64_t sequence, double retry, unsigned attempts);
int store_reject_context(Store *store, int64_t sequence, const char *source);
int store_delivery_done(Store *store, int64_t sequence);
int store_attachment_done(Store *store, int64_t sequence);
int store_cleanup_next(Store *store, char **key);
int store_cleanup_done(Store *store, const char *key);
void delivery_clear(Delivery *delivery);
void context_clear(Context *context);

#endif
