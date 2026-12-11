#ifndef WECHAT_DOTS_BRIDGE_H
#define WECHAT_DOTS_BRIDGE_H

#include "wechat_ilink.h"

#include <curl/curl.h>

typedef struct {
    CURL *easy;
    CURLSH *share;
    double retry_at;
    const char *ca_file;
} HttpClient;

typedef struct {
    long status;
    Bytes body;
    char *encrypted_param;
} HttpResponse;

typedef int (*HttpRead)(void *, size_t, void *, size_t, size_t *, BridgeError *);
typedef int (*HttpWrite)(void *, const uint8_t *, size_t, BridgeError *);

typedef struct SpoolPool SpoolPool;
typedef struct Spool Spool;

typedef struct {
    const uint8_t *data;
    size_t length;
    void *mapping;
} SpoolReadView;

typedef struct {
    char *name;
    Spool *source;
} StagedFile;

enum { BRIDGE_SOURCE_UNAVAILABLE = -10001, BRIDGE_HISTORY_EXPIRED = -10002, BRIDGE_RATE_LIMITED = -10003,
       BRIDGE_NOT_SUBMITTED = -10004,
       BRIDGE_TEXT_CAPACITY = 2048, BRIDGE_FILE_CAPACITY = 1000000 };

typedef struct {
    Bytes text;
    Attachment *files;
    size_t count;
    Spool *raw_source;
    SpoolReadView raw_view;
    int64_t received_ms;
} Reply;

/* Owned outputs are initially zeroed; release them with the matching clear function. */
int bytes_append(Bytes *bytes, const void *source, size_t size);
/* Reserve room for size payload bytes and their trailing NUL, preserving len. */
int bytes_reserve(Bytes *bytes, size_t size);
int bytes_base64_encode(const void *data, size_t len, int url_safe, int padded, Bytes *dest);
/* Consume up to groups complete quartets, stopping before any non-alphabet byte.
   The caller provides 4 * groups input bytes and space for 3 * groups output bytes. */
size_t base64_decode_groups(const uint8_t *input, size_t groups, uint8_t *output);
int base64_digit(uint8_t byte);
/* Decoders return -1 for malformed input and DECODE_NO_MEMORY for a retryable allocation failure. */
enum { DECODE_NO_MEMORY = -2 };
int bytes_base64_decode(const char *text, size_t len, Bytes *dest);
typedef struct {
    enum json_tokener_error status;
    size_t end;
} JsonStatus;
int json_decode_status(const void *data, size_t len, json_object **result, JsonStatus *details);
int json_decode(const void *data, size_t len, json_object **result);
void reply_clear(Reply *reply);

int bridge_error(BridgeError *error, const char *service, long status,
                 int code, const char *reason);
json_object *json_field(const json_object *object, const char *key);
const char *json_string(const json_object *object, const char *key);
json_object *json_parse(const void *data, size_t len);

int http_request(HttpClient *client, const char *method, const char *url,
                 struct curl_slist *headers, const void *body, size_t len,
                 long timeout_ms, HttpResponse *response, BridgeError *error);
int http_request_once(HttpClient *client, const char *method, const char *url,
                      struct curl_slist *headers, const void *body, size_t len,
                      long timeout_ms, HttpResponse *response, BridgeError *error);
int http_transfer(HttpClient *client, const char *method, const char *url,
                  struct curl_slist *headers, size_t upload_size, HttpRead read, void *read_context,
                  HttpWrite write, void *write_context, long timeout_ms, HttpResponse *response,
                  BridgeError *error);
void http_close(HttpClient *client);
void response_clear(HttpResponse *response);
char *http_escape(const char *value);
void http_interrupt(void);

SpoolPool *spool_pool_open(const char *private_directory, BridgeError *error);
void spool_pool_close(SpoolPool *pool);
/* SIZE_MAX means unknown. A NULL key names transient working data only. */
Spool *spool_open(SpoolPool *pool, const char *key, size_t expected, BridgeError *error);
void spool_close(Spool *spool);
int spool_expect(Spool *spool, size_t expected, BridgeError *error);
int spool_append(Spool *spool, const void *data, size_t length, BridgeError *error);
int spool_seal(Spool *spool, BridgeError *error);
int spool_keep(Spool *spool, BridgeError *error);
int spool_is_ready(const Spool *spool);
size_t spool_length(const Spool *spool);
const uint8_t *spool_data(const Spool *spool);
int spool_read_view(const Spool *spool, SpoolReadView *view, BridgeError *error);
void spool_view_close(SpoolReadView *view);
int spool_md5(Spool *spool, uint8_t digest[16], BridgeError *error);
int spool_read(const Spool *spool, size_t offset, void *output, size_t capacity, size_t *count,
               BridgeError *error);
int spool_http_read(void *spool, size_t offset, void *output, size_t capacity, size_t *count,
                    BridgeError *error);
int spool_http_write(void *spool, const uint8_t *data, size_t length, BridgeError *error);
int spool_forget(SpoolPool *pool, const char *key, BridgeError *error);

typedef struct Gmail Gmail;
typedef struct PubSub PubSub;
enum { GMAIL_LABEL_PENDING = 1 };
enum { GMAIL_PROFILE = 1, GMAIL_HISTORY = 2, GMAIL_LIST = 5, GMAIL_METADATA = 20,
       GMAIL_BODY = 60, GMAIL_ATTACHMENT = 20, GMAIL_SEND = 100, GMAIL_WATCH = 100 };
typedef int (*GmailCharge)(void *context, unsigned units, int sending, BridgeError *error);
enum { GOOGLE_ONCE = 1, GOOGLE_EMPTY_LIST = 2 };
int google_request_json(HttpClient *http, const char *service, const char *method, const char *url,
                        const char *token, const char *content_type, const Bytes *body, long timeout_ms,
                        int options, json_object **result, BridgeError *error);
int google_save_token(json_object *response, int64_t now, char **token, int64_t *deadline,
                      BridgeError *error);
uint64_t gmail_history_id(const char *decimal);
PubSub *pubsub_open(json_object *key, const char *account, CURLSH *cache, BridgeError *error);
void pubsub_close(PubSub *sub);
const char *pubsub_topic(const PubSub *sub);
double pubsub_retry_at(const PubSub *sub);
int pubsub_pull(PubSub *sub, json_object **ack, uint64_t *history, BridgeError *error);
int pubsub_ack(PubSub *sub, json_object *ack, BridgeError *error);
Gmail *gmail_open(json_object *config, BridgeError *error);
void gmail_close(Gmail *gmail);
const char *gmail_account(const Gmail *gmail);
const char *gmail_dotmail(const Gmail *gmail);
const char *gmail_label(const Gmail *gmail);
int gmail_set_label(Gmail *gmail, const char *id);
int gmail_check_label(Gmail *gmail, BridgeError *error);
int gmail_has_label(const json_object *entry, const char *id);
void gmail_use_quota(Gmail *gmail, GmailCharge charge, void *context);
int64_t gmail_refresh_at(const Gmail *gmail);
double gmail_retry_at(const Gmail *gmail);
void gmail_use_tls_cache(Gmail *gmail, CURLSH *cache);
void gmail_use_spool_pool(Gmail *gmail, SpoolPool *pool);
int gmail_check_account(Gmail *gmail, BridgeError *error);
int gmail_watch(Gmail *gmail, const char *topic, uint64_t *history, int64_t *expires_ms,
                BridgeError *error);
int gmail_history(Gmail *gmail, uint64_t start, const char *page, json_object **result,
                  BridgeError *error);
int gmail_ensure_token(Gmail *gmail, BridgeError *error);
int gmail_send(Gmail *gmail, const char *task_id, const char *text,
               const Attachment *files, size_t count, char **sent_id, BridgeError *error);
int gmail_send_staged(Gmail *gmail, const char *task_id, const char *text, const StagedFile *files,
                      size_t count, char **sent_id, BridgeError *error);
int gmail_recover(Gmail *gmail, const char *task_id, char **sent_id, BridgeError *error);
int64_t gmail_sent_ms(const Gmail *gmail);
int gmail_list(Gmail *gmail, const char *query, const char *page_token,
               json_object **result, BridgeError *error);
int gmail_list_before_filter(Gmail *gmail, const char *query, const char *page_token,
                             json_object **result, BridgeError *error);
/* Returns zero milliseconds for deleted, out-of-scope, and unauthenticated mail. */
int gmail_metadata(Gmail *gmail, const char *message_id, int64_t *authenticated_received_ms,
                   BridgeError *error);
int gmail_inspect_message(Gmail *gmail, const char *message_id, int64_t *authenticated_received_ms,
                          int64_t *internal_ms, BridgeError *error);
int gmail_inspect_before_filter(Gmail *gmail, const char *message_id, int64_t *received_ms,
                               BridgeError *error);
int gmail_read_reply(Gmail *gmail, const char *message_id, Reply *reply, BridgeError *error);
int gmail_fetch_file(Gmail *gmail, const char *message_id, const Attachment *file,
                    Bytes *dest, BridgeError *error);
int gmail_fetch_staged(Gmail *gmail, const char *message_id, const Attachment *file,
                       Spool *dest, BridgeError *error);

#endif
