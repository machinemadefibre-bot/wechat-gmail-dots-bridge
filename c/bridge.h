#ifndef WECHAT_DOTS_BRIDGE_H
#define WECHAT_DOTS_BRIDGE_H

#include "wechat_ilink.h"

#include <curl/curl.h>

typedef struct {
    CURL *easy;
    CURLSH *share;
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

enum { BRIDGE_SOURCE_UNAVAILABLE = -10001, BRIDGE_TEXT_CAPACITY = 2048, BRIDGE_FILE_CAPACITY = 1000000 };

typedef struct {
    Bytes text;
    Attachment *files;
    size_t count;
    Spool *raw_source;
    SpoolReadView raw_view;
} Reply;

/* Owned outputs are initially zeroed; release them with the matching clear function. */
int bytes_append(Bytes *bytes, const void *source, size_t size);
int bytes_base64_encode(const void *data, size_t len, int url_safe, int padded, Bytes *dest);
int bytes_base64_decode(const char *text, size_t len, Bytes *dest);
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
Gmail *gmail_open(json_object *config, BridgeError *error);
void gmail_close(Gmail *gmail);
const char *gmail_account(const Gmail *gmail);
const char *gmail_dotmail(const Gmail *gmail);
int64_t gmail_refresh_at(const Gmail *gmail);
void gmail_use_tls_cache(Gmail *gmail, CURLSH *cache);
void gmail_use_spool_pool(Gmail *gmail, SpoolPool *pool);
int gmail_check_account(Gmail *gmail, BridgeError *error);
int gmail_ensure_token(Gmail *gmail, BridgeError *error);
int gmail_send(Gmail *gmail, const char *task_id, const char *text,
               const Attachment *files, size_t count, char **sent_id, BridgeError *error);
int gmail_send_staged(Gmail *gmail, const char *task_id, const char *text, const StagedFile *files,
                      size_t count, char **sent_id, BridgeError *error);
int gmail_recover(Gmail *gmail, const char *task_id, char **sent_id, BridgeError *error);
int gmail_list(Gmail *gmail, const char *query, const char *page_token,
               json_object **result, BridgeError *error);
/* Returns zero milliseconds for deleted, out-of-scope, and unauthenticated mail. */
int gmail_metadata(Gmail *gmail, const char *message_id, int64_t *authenticated_received_ms,
                   BridgeError *error);
int gmail_read_reply(Gmail *gmail, const char *message_id, Reply *reply, BridgeError *error);
int gmail_fetch_file(Gmail *gmail, const char *message_id, const Attachment *file,
                    Bytes *dest, BridgeError *error);
int gmail_fetch_staged(Gmail *gmail, const char *message_id, const Attachment *file,
                       Spool *dest, BridgeError *error);

#endif
