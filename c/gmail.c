#define _POSIX_C_SOURCE 200809L

#include "bridge.h"
#include "mailbox.h"

#include <ctype.h>
#include <errno.h>
#include <iconv.h>
#include <inttypes.h>
#include <limits.h>
#include <libetpan/mailmime_content.h>
#include <libetpan/mailmime_decode.h>
#include <libetpan/mailmime_types_helper.h>
#include <libetpan/mmapstring.h>
#include <libxml/HTMLparser.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

static const char api_base[] = "https://gmail.googleapis.com/gmail/v1/users/me";
static const char upload_base[] = "https://gmail.googleapis.com/upload/gmail/v1/users/me";
static const char token_url[] = "https://oauth2.googleapis.com/token";

struct Gmail {
    HttpClient http;
    SpoolPool *pool;
    char *client_id;
    char *client_secret;
    char *refresh_token;
    char *account;
    char *dotmail;
    char *label;
    GmailCharge charge;
    void *quota_context;
    char *access_token;
    int64_t access_deadline;
    int64_t sent_ms;
};

typedef struct {
    const char *name;
    const char *value;
} Parameter;

/* A bounded view borrowed from a still-live string or Bytes buffer. */
typedef struct {
    const char *data;
    size_t len;
} Span;

static Span span(const char *value)
{
    return (Span){value ? value : "", value ? strlen(value) : 0};
}

static void advance(Span *input, size_t count)
{
    input->data += count;
    input->len -= count;
}

static Span trim(Span value)
{
    while (value.len && isspace((unsigned char)value.data[0])) {
        value.data++;
        value.len--;
    }
    while (value.len && isspace((unsigned char)value.data[value.len - 1]))
        value.len--;
    return value;
}

static int span_equal(Span left, Span right)
{
    if (left.len != right.len)
        return 0;
    for (size_t i = 0; i < left.len; i++) {
        if (tolower((unsigned char)left.data[i]) != tolower((unsigned char)right.data[i]))
            return 0;
    }
    return 1;
}

static int equal(const char *left, const char *right)
{
    return left && right && span_equal(span(left), span(right));
}

static int starts_with(Span value, const char *prefix)
{
    Span start = span(prefix);
    return value.len >= start.len && span_equal((Span){value.data, start.len}, start);
}

static int ends_with(Span value, const char *suffix)
{
    Span end = span(suffix);
    return value.len >= end.len &&
           span_equal((Span){value.data + value.len - end.len, end.len}, end);
}

static Span next_mime_word(Span *line)
{
    while (line->len && isspace((unsigned char)line->data[0]))
        advance(line, 1);
    size_t length = 0;
    while (length < line->len && line->data[length] != '#' &&
           !isspace((unsigned char)line->data[length]))
        length++;
    Span word = {line->data, length};
    advance(line, length);
    return word;
}

/* Use the host media registry in each direction and retain a generic fallback. */
static char *lookup_mime(const char *value, int from_extension)
{
    if (!value || !*value)
        return NULL;
    FILE *registry = fopen("/etc/mime.types", "r");
    if (!registry)
        return NULL;

    char *line = NULL;
    size_t capacity = 0;
    char *result = NULL;
    ssize_t length;
    Span query = span(value);
    while (!result && (length = getline(&line, &capacity, registry)) >= 0) {
        Span words = {line, (size_t)length};
        Span type = next_mime_word(&words);
        if (!type.len)
            continue;
        if (!from_extension) {
            if (span_equal(type, query)) {
                Span suffix = next_mime_word(&words);
                if (suffix.len)
                    result = strndup(suffix.data, suffix.len);
            }
            continue;
        }
        Span suffix;
        while ((suffix = next_mime_word(&words)).len) {
            if (span_equal(suffix, query)) {
                result = strndup(type.data, type.len);
                break;
            }
        }
    }
    free(line);
    fclose(registry);
    return result;
}

static int append_string(Bytes *bytes, const char *value)
{
    return bytes_append(bytes, value, strlen(value));
}

static int append_format(Bytes *bytes, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

static int append_format(Bytes *bytes, const char *format, ...)
{
    char buffer[256];
    va_list arguments;
    va_list measure;
    va_start(arguments, format);
    va_copy(measure, arguments);
    int size = vsnprintf(buffer, sizeof(buffer), format, measure);
    va_end(measure);
    int result = -1;
    if (size >= 0 && (size_t)size < sizeof(buffer)) {
        result = bytes_append(bytes, buffer, (size_t)size);
    } else if (size >= 0) {
        char *text = malloc((size_t)size + 1);
        if (text) {
            if (vsnprintf(text, (size_t)size + 1, format, arguments) == size)
                result = bytes_append(bytes, text, (size_t)size);
            free(text);
        }
    }
    va_end(arguments);
    return result;
}

static int append_parameters(Bytes *output, const Parameter *params, size_t count, int query)
{
    int first = 1;
    for (size_t i = 0; i < count; i++) {
        if (!params[i].value)
            continue;
        char *escaped = http_escape(params[i].value);
        if (!escaped)
            return -1;
        int status = append_format(output, "%s%s=%s", first ? (query ? "?" : "") : "&",
                                   params[i].name, escaped);
        free(escaped);
        if (status)
            return -1;
        first = 0;
    }
    return 0;
}

static int header_safe(const char *value)
{
    return value && *value && !strpbrk(value, "\r\n");
}

static int mailbox_configured(const char *value)
{
    const char *at = value ? strrchr(value, '@') : NULL;
    return header_safe(value) && at && at != value && at[1];
}

static int append_header(struct curl_slist **list, const char *header)
{
    struct curl_slist *added = curl_slist_append(*list, header);
    if (!added)
        return -1;
    *list = added;
    return 0;
}

static int request_headers(struct curl_slist **headers, const char *token,
                           const char *content_type, int upload)
{
    if (append_header(headers, "Accept: application/json") ||
        (content_type && append_header(headers, content_type)) ||
        (upload && append_header(headers, "Expect:")))
        return -1;
    if (!token)
        return 0;
    Bytes authorization = {0};
    char storage[512];
    bytes_use_fixed(&authorization, storage, sizeof(storage));
    int status = append_format(&authorization, "Authorization: Bearer %s", token) ||
                 append_header(headers, (const char *)authorization.data);
    bytes_clear(&authorization);
    return status ? -1 : 0;
}

static double monotonic_seconds(void)
{
    struct timespec stamp;
    if (clock_gettime(CLOCK_MONOTONIC, &stamp))
        return 0;
    return (double)stamp.tv_sec + stamp.tv_nsec / 1e9;
}

static int quota_exhausted(const HttpResponse *response)
{
    if (response->status != 403)
        return response->status == 429;
    json_object *body = json_parse(response->body.data, response->body.len);
    json_object *error = json_field(body, "error");
    int limited = equal(json_string(error, "status"), "RESOURCE_EXHAUSTED");
    json_object *causes = json_field(error, "errors");
    size_t count = json_object_is_type(causes, json_type_array) ? json_object_array_length(causes) : 0;
    for (size_t i = 0; !limited && i < count; i++) {
        const char *reason = json_string(json_object_array_get_idx(causes, i), "reason");
        limited = equal(reason, "rateLimitExceeded") || equal(reason, "userRateLimitExceeded") ||
                  equal(reason, "dailyLimitExceeded") || equal(reason, "quotaExceeded");
    }
    json_object_put(body);
    return limited;
}

static int google_rejected(HttpClient *http, const char *service, const HttpResponse *response,
                           BridgeError *error)
{
    curl_off_t delay = 0;
    if (http->easy)
        curl_easy_getinfo(http->easy, CURLINFO_RETRY_AFTER, &delay);
    if (delay > 0 || quota_exhausted(response)) {
        http->retry_at = monotonic_seconds() + (delay > 0 ? (double)delay : 1);
        return bridge_error(error, service, response->status, BRIDGE_RATE_LIMITED, "retry deferred by Google");
    }
    return bridge_error(error, service, response->status, 0, "request rejected");
}

static int google_ready(HttpClient *http, const char *service, BridgeError *error)
{
    if (http->retry_at > 0) {
        if (monotonic_seconds() < http->retry_at)
            return bridge_error(error, service, 429, BRIDGE_RATE_LIMITED, "waiting for Google quota");
        http->retry_at = 0;
    }
    return 0;
}

static int response_object(const char *service, long http_status, const Bytes *body,
                           json_object **result, BridgeError *error)
{
    JsonStatus details;
    int rc = json_decode_status(body->data, body->len, result, &details);
    if (rc == 0 && json_object_is_type(*result, json_type_object))
        return 0;
    json_object_put(*result);
    *result = NULL;
    /* BridgeError strings are borrowed. Never copy the URL, response, or mail headers. */
    static _Thread_local char diagnostic[160];
    const char *kind = !body->len ? "empty body" :
                       body->len > INT_MAX ? "oversize" :
                       rc == DECODE_NO_MEMORY ? "allocation failed" :
                       !rc ? "not an object" :
                       details.status == json_tokener_continue || details.status == json_tokener_error_parse_eof
                           ? "truncated" : json_tokener_error_desc(details.status);
    snprintf(diagnostic, sizeof diagnostic, "invalid JSON response (%s, bytes=%zu, offset=%zu)",
             kind, body->len, details.end);
    return bridge_error(error, service, http_status, 0, diagnostic);
}

int google_request_json(HttpClient *http, const char *service, const char *method,
                        const char *url, const char *token, const char *content_type,
                        const Bytes *body, long timeout_ms, int options, json_object **result,
                        BridgeError *error)
{
    HttpResponse response = {0};
    struct curl_slist *headers = NULL;
    int status = -1;
    *result = NULL;

    if (google_ready(http, service, error))
        return -1;
    if (request_headers(&headers, token, content_type, body != NULL)) {
        bridge_error(error, service, 0, 0, "cannot build HTTP headers");
        goto cleanup;
    }
    /* libcurl borrows headers and body until this synchronous request returns. */
    if (((options & GOOGLE_ONCE) ? http_request_once : http_request)(
            http, method, url, headers, body ? body->data : NULL, body ? body->len : 0,
            timeout_ms, &response, error)) {
        if (error)
            error->service = service;
        goto cleanup;
    }
    if (response.status < 200 || response.status >= 300) {
        google_rejected(http, service, &response, error);
        goto cleanup;
    }
    /* A sparse messages.list projection can yield 204 when no fields are present.
       A 200 response must still contain a complete object, even for an empty list. */
    if (response.status == 204 && !response.body.len && (options & GOOGLE_EMPTY_LIST)) {
        *result = json_object_new_object();
        status = *result ? 0 : bridge_error(error, service, response.status, 0, "cannot allocate empty list");
    } else {
        status = response_object(service, response.status, &response.body, result, error);
    }

cleanup:
    curl_slist_free_all(headers);
    response_clear(&response);
    return status;
}

Gmail *gmail_open(json_object *config, BridgeError *error)
{
    const char *client_id = json_string(config, "client_id");
    const char *secret = json_string(config, "client_secret");
    const char *refresh = json_string(config, "refresh_token");
    const char *account = json_string(config, "account");
    const char *dotmail = json_string(config, "dotmail");
    json_object *value = NULL;
    int filtered = !json_object_get_boolean(json_field(config, "sender_only")) &&
                   json_object_object_get_ex(config, "label_id", &value);
    const char *label = json_string(config, "label_id");
    if (!client_id || !*client_id || !secret || !*secret || !refresh || !*refresh ||
        (filtered && (!label || !*label || strlen(label) != (size_t)json_object_get_string_len(value))) ||
        !mailbox_configured(account) || !mailbox_configured(dotmail)) {
        bridge_error(error, "Gmail", 0, 0, "invalid Gmail configuration");
        return NULL;
    }

    Gmail *gmail = calloc(1, sizeof(*gmail));
    if (gmail) {
        gmail->client_id = strdup(client_id);
        gmail->client_secret = strdup(secret);
        gmail->refresh_token = strdup(refresh);
        gmail->account = strdup(account);
        gmail->dotmail = strdup(dotmail);
        if (gmail->client_id && gmail->client_secret && gmail->refresh_token &&
            gmail->account && gmail->dotmail && (!filtered || !gmail_set_label(gmail, label)))
            return gmail;
    }
    gmail_close(gmail);
    bridge_error(error, "Gmail", 0, 0, "cannot allocate Gmail configuration");
    return NULL;
}

void gmail_close(Gmail *gmail)
{
    if (!gmail)
        return;
    http_close(&gmail->http);
    free(gmail->client_id);
    free(gmail->client_secret);
    free(gmail->refresh_token);
    free(gmail->account);
    free(gmail->dotmail);
    free(gmail->label);
    free(gmail->access_token);
    free(gmail);
}

const char *gmail_account(const Gmail *gmail)
{
    return gmail->account;
}

const char *gmail_dotmail(const Gmail *gmail)
{
    return gmail->dotmail;
}

const char *gmail_label(const Gmail *gmail)
{
    return gmail->label;
}

int gmail_set_label(Gmail *gmail, const char *id)
{
    char *copy = id && *id ? strdup(id) : NULL;
    if (!copy)
        return -1;
    free(gmail->label);
    gmail->label = copy;
    return 0;
}

void gmail_use_quota(Gmail *gmail, GmailCharge charge, void *context)
{
    gmail->charge = charge;
    gmail->quota_context = context;
}

int64_t gmail_refresh_at(const Gmail *gmail)
{
    return gmail->access_deadline;
}

double gmail_retry_at(const Gmail *gmail)
{
    return gmail->http.retry_at;
}

void gmail_use_tls_cache(Gmail *gmail, CURLSH *cache)
{
    gmail->http.share = cache;
}

void gmail_use_spool_pool(Gmail *gmail, SpoolPool *pool)
{
    gmail->pool = pool;
}

void reply_clear(Reply *reply)
{
    bytes_clear(&reply->text);
    for (size_t i = 0; i < reply->count; i++)
        attachment_clear(&reply->files[i]);
    free(reply->files);
    spool_view_close(&reply->raw_view);
    spool_close(reply->raw_source);
    *reply = (Reply){0};
}

int google_save_token(json_object *response, int64_t now, char **token, int64_t *deadline,
                      BridgeError *error)
{
    const char *access = json_string(response, "access_token");
    if (!header_safe(access))
        return bridge_error(error, "Google OAuth", 0, 0, "invalid access token response");
    char *replacement = strdup(access);
    if (!replacement)
        return bridge_error(error, "Google OAuth", 0, 0, "cannot retain access token");
    json_object *expires = json_field(response, "expires_in");
    int64_t lifetime = expires ? json_object_get_int64(expires) : 3600;
    int64_t refresh_after = lifetime > 45 ? lifetime - 45 : (lifetime > 0 ? lifetime : 1);
    free(*token);
    *token = replacement;
    *deadline = refresh_after > INT64_MAX - now ? INT64_MAX : now + refresh_after;
    return 0;
}

int gmail_ensure_token(Gmail *gmail, BridgeError *error)
{
    if (google_ready(&gmail->http, "Gmail", error))
        return -1;
    int64_t now = (int64_t)monotonic_seconds();
    if (gmail->access_token && now < gmail->access_deadline)
        return 0;

    const Parameter form[] = {
        {"client_id", gmail->client_id}, {"client_secret", gmail->client_secret},
        {"refresh_token", gmail->refresh_token}, {"grant_type", "refresh_token"},
    };
    Bytes body = {0};
    json_object *result = NULL;
    int status = -1;
    if (append_parameters(&body, form, sizeof(form) / sizeof(form[0]), 0)) {
        bridge_error(error, "Google OAuth", 0, 0, "cannot build refresh request");
        goto cleanup;
    }
    if (google_request_json(&gmail->http, "Google OAuth", "POST", token_url, NULL,
                     "Content-Type: application/x-www-form-urlencoded", &body,
                     20000, 0, &result, error))
        goto cleanup;

    status = google_save_token(result, now, &gmail->access_token, &gmail->access_deadline, error);

cleanup:
    json_object_put(result);
    bytes_clear(&body);
    return status;
}

/* Charge actual REST attempts, including pagination, retries and unsuccessful responses. */
typedef struct {
    unsigned cost;
    const char *service;
} GmailRequest;

static GmailRequest describe_request(const char *endpoint, const Parameter *params, size_t count)
{
    if (!strcmp(endpoint, "/history"))
        return (GmailRequest){GMAIL_HISTORY, "Gmail history.list"};
    if (!strcmp(endpoint, "/messages"))
        return (GmailRequest){GMAIL_LIST, "Gmail messages.list"};
    if (!strcmp(endpoint, "/watch"))
        return (GmailRequest){GMAIL_WATCH, "Gmail watch"};
    if (!strcmp(endpoint, "/messages/send"))
        return (GmailRequest){GMAIL_SEND, "Gmail messages.send"};
    if (!strcmp(endpoint, "/profile"))
        return (GmailRequest){GMAIL_PROFILE, "Gmail getProfile"};
    if (!strncmp(endpoint, "/labels/", 8))
        return (GmailRequest){GMAIL_PROFILE, "Gmail labels.get"};
    if (strstr(endpoint, "/attachments/"))
        return (GmailRequest){GMAIL_ATTACHMENT, "Gmail attachments.get"};
    for (size_t i = 0; i < count; i++)
        if (!strcmp(params[i].name, "format") &&
            (equal(params[i].value, "metadata") || equal(params[i].value, "minimal")))
            return (GmailRequest){GMAIL_METADATA, "Gmail messages.get metadata"};
    return (GmailRequest){GMAIL_BODY, "Gmail messages.get body"};
}

static int reserve_request(Gmail *gmail, GmailRequest request, int upload, BridgeError *error)
{
    return gmail->charge ? gmail->charge(gmail->quota_context, request.cost, upload, error) : 0;
}

static int gmail_request(Gmail *gmail, const char *endpoint, const Parameter *params,
                         size_t count, const Bytes *body, int upload,
                         json_object **result, BridgeError *error)
{
    *result = NULL;
    if (gmail_ensure_token(gmail, error))
        return -1;

    Bytes url = {0};
    char storage[512];
    bytes_use_fixed(&url, storage, sizeof(storage));
    int status;
    if (append_string(&url, upload ? upload_base : api_base) || append_string(&url, endpoint) ||
        append_parameters(&url, params, count, 1)) {
        status = bridge_error(error, "Gmail", 0, 0, "cannot build request URL");
    } else {
        const char *content_type = upload ? "Content-Type: message/rfc822" :
                                   (body ? "Content-Type: application/json" : NULL);
        int attempts = body ? 1 : 2;
        BridgeError local_error = {0};
        BridgeError *reported = error ? error : &local_error;
        GmailRequest request = describe_request(endpoint, params, count);
        int options = upload ? GOOGLE_ONCE : !strcmp(endpoint, "/messages") ? GOOGLE_EMPTY_LIST : 0;
        do {
            status = reserve_request(gmail, request, upload, reported);
            if (status)
                break;
            status = google_request_json(&gmail->http, request.service, body ? "POST" : "GET",
                                  (const char *)url.data, gmail->access_token, content_type,
                                  body, upload ? 60000 : 20000, options, result, reported);
            if (!status || reported->http_status != 401)
                break;
            gmail->access_deadline = 0;
        } while (--attempts && !gmail_ensure_token(gmail, reported));
    }
    bytes_clear(&url);
    return status;
}

static int gmail_stream_request(Gmail *gmail, const char *endpoint, const Parameter *params,
                                size_t count, size_t upload_size, HttpRead reader, void *source,
                                HttpWrite writer, void *sink, HttpResponse *response,
                                BridgeError *error)
{
    if (gmail_ensure_token(gmail, error))
        return -1;
    Bytes url = {0};
    char storage[512];
    bytes_use_fixed(&url, storage, sizeof(storage));
    struct curl_slist *headers = NULL;
    int upload = reader != NULL;
    int status;
    if (append_string(&url, upload ? upload_base : api_base) || append_string(&url, endpoint) ||
        append_parameters(&url, params, count, 1) ||
        request_headers(&headers, gmail->access_token, upload ? "Content-Type: message/rfc822" : NULL,
                        upload)) {
        status = bridge_error(error, upload ? "Gmail MIME" : "Gmail", 0, 0, "cannot build media request");
    } else if (!(status = reserve_request(gmail, describe_request(endpoint, params, count), upload, error))) {
        status = http_transfer(&gmail->http, upload ? "POST" : "GET", (const char *)url.data,
                               headers, upload_size, reader, source, writer, sink, 60000,
                               response, error);
        if (response->status == 401)
            gmail->access_deadline = 0;
        if (!status && (response->status < 200 || response->status >= 300))
            status = google_rejected(&gmail->http, "Gmail", response, error);
    }
    curl_slist_free_all(headers);
    bytes_clear(&url);
    return status;
}

int gmail_check_account(Gmail *gmail, BridgeError *error)
{
    const Parameter fields[] = {{"fields", "emailAddress"}};
    json_object *result = NULL;
    if (gmail_request(gmail, "/profile", fields, 1, NULL, 0, &result, error))
        return -1;
    int matches = equal(json_string(result, "emailAddress"), gmail->account);
    json_object_put(result);
    return matches ? 0 : bridge_error(error, "Gmail", 0, 0, "authorized Gmail account differs");
}

uint64_t gmail_history_id(const char *decimal)
{
    uint64_t value = 0;
    if (!decimal || !*decimal)
        return 0;
    for (; *decimal; decimal++) {
        unsigned digit = (unsigned char)*decimal - (unsigned)'0';
        if (digit > 9 || value > (UINT64_MAX - digit) / 10)
            return 0;
        value = value * 10 + digit;
    }
    return value;
}

int gmail_check_label(Gmail *gmail, BridgeError *error)
{
    if (!gmail->label)
        return 0;
    char *encoded = http_escape(gmail->label);
    Bytes endpoint = {0};
    json_object *response = NULL;
    const Parameter fields[] = {{"fields", "id"}};
    int rc;
    if (!encoded || append_format(&endpoint, "/labels/%s", encoded)) {
        rc = bridge_error(error, "Gmail label", 0, 0, "cannot build label request");
    } else {
        rc = gmail_request(gmail, (const char *)endpoint.data, fields, 1, NULL, 0, &response, error);
        const char *id = json_string(response, "id");
        if (!rc && (!id || strcmp(id, gmail->label)))
            rc = bridge_error(error, "Gmail label", 0, 0, "label mismatch");
        if (rc && error)
            error->service = "Gmail label";
    }
    free(encoded);
    bytes_clear(&endpoint);
    json_object_put(response);
    return rc;
}

int gmail_watch(Gmail *gmail, const char *topic, uint64_t *history, int64_t *expires_ms,
                BridgeError *error)
{
    json_object *name = json_object_new_string(topic);
    const char *quoted = name ? json_object_to_json_string_ext(name, JSON_C_TO_STRING_PLAIN) : NULL;
    json_object *label = gmail->label ? json_object_new_string(gmail->label) : NULL;
    const char *filter = label ? json_object_to_json_string_ext(label, JSON_C_TO_STRING_PLAIN) : NULL;
    Bytes body = {0};
    json_object *response = NULL;
    int rc;
    if (!quoted || (gmail->label && !filter) ||
        (filter ? append_format(&body, "{\"topicName\":%s,\"labelIds\":[%s],\"labelFilterBehavior\":\"INCLUDE\"}",
                                quoted, filter) : append_format(&body, "{\"topicName\":%s}", quoted))) {
        rc = bridge_error(error, "Gmail watch", 0, 0, "cannot build watch request");
    } else if ((rc = gmail_request(gmail, "/watch", NULL, 0, &body, 0, &response, error)) == 0) {
        *history = gmail_history_id(json_string(response, "historyId"));
        uint64_t expiry = gmail_history_id(json_string(response, "expiration"));
        if (!*history || !expiry || expiry > INT64_MAX)
            rc = bridge_error(error, "Gmail watch", 0, 0, "invalid watch response");
        else
            *expires_ms = (int64_t)expiry;
    }
    if (rc && error)
        error->service = "Gmail watch";
    json_object_put(response);
    bytes_clear(&body);
    json_object_put(name);
    json_object_put(label);
    return rc;
}

int gmail_history(Gmail *gmail, uint64_t start, const char *page, json_object **result,
                  BridgeError *error)
{
    char cursor[21];
    snprintf(cursor, sizeof cursor, "%" PRIu64, start);
    const Parameter params[] = {
        {"startHistoryId", cursor}, {"historyTypes", "messageAdded"}, {"pageToken", page},
        {"labelId", gmail->label}, {"historyTypes", gmail->label ? "labelAdded" : NULL},
        {"fields", gmail->label ? "nextPageToken,historyId,history(messagesAdded(message(id,labelIds)),"
                                 "labelsAdded(message(id,labelIds),labelIds))"
                               : "nextPageToken,historyId,history(messagesAdded(message(id)))"}
    };
    int rc = gmail_request(gmail, "/history", params, sizeof params / sizeof params[0],
                           NULL, 0, result, error);
    if (rc && error && error->http_status == 404)
        error->remote_code = BRIDGE_HISTORY_EXPIRED;
    return rc;
}

static int message_identifier(Gmail *gmail, const char *id, Bytes *value)
{
    if (!header_safe(id) || strpbrk(id, "<>@ \t"))
        return -1;
    return append_format(value, "<%s@%s>", id, strrchr(gmail->account, '@') + 1);
}

int mail_message_identifier(const char *account, const char *task_id, Bytes *identifier)
{
    if (!mailbox_configured(account))
        return -1;
    Gmail view = {.account = (char *)account};
    return message_identifier(&view, task_id, identifier);
}

static int append_date(Bytes *mail)
{
    static const char *const weekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    time_t now = time(NULL);
    struct tm utc;
    if (!gmtime_r(&now, &utc))
        return -1;
    return append_format(mail, "Date: %s, %02d %s %04d %02d:%02d:%02d +0000\r\n",
                         weekdays[utc.tm_wday], utc.tm_mday, months[utc.tm_mon],
                         utc.tm_year + 1900, utc.tm_hour, utc.tm_min, utc.tm_sec);
}

enum { mime_line_input = 57 };
static const char mime_boundary[] = "wechat-dots-bridge-parts";

static int base64_wire_size(size_t input, size_t *output)
{
    size_t groups = input / 3 + (input % 3 != 0);
    size_t rows = input / mime_line_input + (input % mime_line_input != 0);
    if (groups > (SIZE_MAX - rows * 2) / 4)
        return -1;
    *output = groups * 4 + rows * 2;
    return 0;
}

static int append_base64_lines(Bytes *mail, const uint8_t *data, size_t remaining)
{
    if (!remaining)
        return 0;
    size_t wire;
    if (base64_wire_size(remaining, &wire) || wire > SIZE_MAX - mail->len ||
        bytes_reserve(mail, mail->len + wire))
        return -1;
    uint8_t *output = mail->data + mail->len;
    /* Encode straight into the destination. CR replaces EVP's per-line NUL. */
    while (remaining) {
        size_t length = remaining < mime_line_input ? remaining : mime_line_input;
        output += EVP_EncodeBlock(output, data, (int)length);
        *output++ = '\r';
        *output++ = '\n';
        data += length;
        remaining -= length;
    }
    *output = 0;
    mail->len += wire;
    return 0;
}

static int append_attachment_name(Bytes *mail, const char *filename)
{
    char *encoded = http_escape(filename && *filename ? filename : "attachment");
    if (!encoded)
        return -1;
    size_t length = strlen(encoded);
    int status;
    if (length <= 58) {
        status = append_format(mail, "Content-Disposition: attachment;\r\n filename*=UTF-8''%s\r\n", encoded);
    } else {
        status = append_string(mail, "Content-Disposition: attachment");
        for (size_t position = 0, index = 0; !status && position < length; index++) {
            size_t end = position;
            while (end < length && end - position < 54)
                end += encoded[end] == '%' && length - end >= 3 ? 3 : 1;
            status = append_format(mail, ";\r\n filename*%zu*=%s%.*s", index,
                                   index ? "" : "UTF-8''", (int)(end - position), encoded + position);
            position = end;
        }
        if (!status)
            status = append_string(mail, "\r\n");
    }
    free(encoded);
    return status;
}

static int append_attachment_type(Bytes *mail, const char *filename)
{
    const char *extension = filename ? strrchr(filename, '.') : NULL;
    char *type = lookup_mime(extension ? extension + 1 : NULL, 1);
    Span mapped = span(type);
    const char *selected = mapped.len && !starts_with(mapped, "message/") && !starts_with(mapped, "multipart/")
                         ? type : "application/octet-stream";
    int status = append_format(mail, "Content-Type: %s\r\n", selected);
    free(type);
    return status;
}

static char *attachment_name(const char *filename, const char *mime_type)
{
    if (filename && *filename)
        return strdup(filename);
    if (equal(mime_type, "message/rfc822"))
        return strdup("attachment.eml");
    char *extension = lookup_mime(mime_type, 0);
    if (!extension)
        return strdup("attachment");
    Bytes name = {0};
    int status = append_format(&name, "attachment.%s", extension);
    free(extension);
    if (status) {
        bytes_clear(&name);
        return NULL;
    }
    return (char *)name.data;
}

static int message_preamble(Gmail *gmail, const char *task_id, const char *body,
                            int multipart, Bytes *mail)
{
    Bytes identifier = {0};
    int status = message_identifier(gmail, task_id, &identifier) ||
                 append_format(mail, "From: %s\r\nTo: %s\r\nSubject: =?UTF-8?B?5b6u5L+h5Lu75Yqh?=\r\n"
                                     "Message-ID: %s\r\nMIME-Version: 1.0\r\n", gmail->account,
                               gmail->dotmail, (const char *)identifier.data) || append_date(mail);
    bytes_clear(&identifier);
    if (status || (multipart && append_format(mail, "Content-Type: multipart/mixed; boundary=\"%s\""
                                               "\r\n\r\n--%s\r\n", mime_boundary, mime_boundary)))
        return -1;
    if (append_string(mail, "Content-Type: text/plain; charset=UTF-8\r\n"
                            "Content-Transfer-Encoding: base64\r\n\r\n"))
        return -1;
    return append_base64_lines(mail, (const uint8_t *)body, body ? strlen(body) : 0);
}

static int attachment_preamble(Bytes *mail, const char *name)
{
    return append_format(mail, "--%s\r\n", mime_boundary) || append_attachment_type(mail, name) ||
           append_attachment_name(mail, name) ||
           append_string(mail, "Content-Transfer-Encoding: base64\r\n\r\n") ? -1 : 0;
}

static int message_end(Bytes *mail)
{
    return append_format(mail, "--%s--\r\n", mime_boundary);
}

static int build_message(Gmail *gmail, const char *task_id, const char *body,
                         const Attachment *files, size_t count, Bytes *mail)
{
    if (message_preamble(gmail, task_id, body, count != 0, mail))
        return -1;
    for (size_t i = 0; i < count; i++) {
        if (attachment_preamble(mail, files[i].name) ||
            append_base64_lines(mail, files[i].content.data, files[i].content.len))
            return -1;
    }
    return count ? message_end(mail) : 0;
}

static const Parameter media_upload[] = {{"uploadType", "media"}, {"fields", "id,internalDate"}};

static int64_t internal_date(json_object *message)
{
    uint64_t ms = gmail_history_id(json_string(message, "internalDate"));
    return ms <= INT64_MAX ? (int64_t)ms : 0;
}

int64_t gmail_sent_ms(const Gmail *gmail)
{
    return gmail->sent_ms;
}

int gmail_send(Gmail *gmail, const char *task_id, const char *text,
               const Attachment *files, size_t count, char **sent_id, BridgeError *error)
{
    *sent_id = NULL;
    gmail->sent_ms = 0;
    Bytes mail = {0};
    char storage[BRIDGE_TEXT_CAPACITY];
    bytes_use_fixed(&mail, storage, sizeof(storage));
    json_object *result = NULL;
    int status = -1;
    if (build_message(gmail, task_id, text, files, count, &mail)) {
        bridge_error(error, "Gmail MIME", 0, 0, "cannot build outgoing message");
        goto cleanup;
    }
    /* The Gmail media endpoint accepts RFC 5322 without a second base64 encoding. */
    status = gmail_request(gmail, "/messages/send", media_upload, 2, &mail, 1, &result, error);
    if (!status) {
        const char *id = json_string(result, "id");
        if (!id || !*id || !(*sent_id = strdup(id)))
            status = bridge_error(error, "Gmail", 0, 0, "sent message identifier unavailable");
        else
            gmail->sent_ms = internal_date(result);
    }

cleanup:
    json_object_put(result);
    bytes_clear(&mail);
    return status;
}

typedef struct {
    Bytes header;
    const Spool *source;
    size_t length;
} MimePiece;

typedef struct {
    MimePiece *pieces;
    size_t count;
    size_t index;
    size_t position;
    size_t length;
    size_t header_offset;
    size_t source_offset;
    Bytes encoded;
    size_t encoded_offset;
} MimeStream;

static void clear_mime_stream(MimeStream *stream)
{
    for (size_t i = 0; i < stream->count; i++)
        bytes_clear(&stream->pieces[i].header);
    free(stream->pieces);
    bytes_clear(&stream->encoded);
}

static int add_wire_size(size_t *length, size_t amount)
{
    if (amount > SIZE_MAX - *length)
        return -1;
    *length += amount;
    return 0;
}

static int prepare_mime_stream(Gmail *gmail, const char *task_id, const char *text,
                               const StagedFile *files, size_t count, MimeStream *stream)
{
    if (count > SIZE_MAX - 2 || count + 2 > SIZE_MAX / sizeof(*stream->pieces))
        return -1;
    stream->pieces = calloc(count + 2, sizeof(*stream->pieces));
    if (!stream->pieces)
        return -1;
    stream->count = count + 2;
    if (message_preamble(gmail, task_id, text, 1, &stream->pieces[0].header) ||
        message_end(&stream->pieces[count + 1].header))
        return -1;

    for (size_t i = 0; i < count; i++) {
        MimePiece *piece = &stream->pieces[i + 1];
        if (!files[i].source || !spool_is_ready(files[i].source) ||
            attachment_preamble(&piece->header, files[i].name))
            return -1;
        piece->source = files[i].source;
        piece->length = spool_length(piece->source);
        size_t wire;
        if (base64_wire_size(piece->length, &wire) || add_wire_size(&stream->length, wire))
            return -1;
    }
    for (size_t i = 0; i < stream->count; i++) {
        if (add_wire_size(&stream->length, stream->pieces[i].header.len))
            return -1;
    }
    return 0;
}

static size_t copy_fragment(uint8_t *output, size_t capacity, const Bytes *fragment, size_t *offset)
{
    size_t available = fragment->len - *offset;
    size_t length = available < capacity ? available : capacity;
    if (length) {
        memcpy(output, fragment->data + *offset, length);
        *offset += length;
    }
    return length;
}

static int encode_mime_chunk(MimeStream *stream, const MimePiece *piece, BridgeError *error)
{
    uint8_t file_buffer[mime_line_input * 1024];
    size_t length = piece->length - stream->source_offset;
    if (length > sizeof(file_buffer))
        length = sizeof(file_buffer);
    const uint8_t *data = spool_data(piece->source);
    if (data) {
        data += stream->source_offset;
    } else {
        size_t filled = 0;
        while (filled < length) {
            size_t bytes = 0;
            if (spool_read(piece->source, stream->source_offset + filled, file_buffer + filled,
                           length - filled, &bytes, error))
                return -1;
            if (!bytes || bytes > length - filled)
                return bridge_error(error, "Gmail MIME", 0, 0, "staged attachment length differs");
            filled += bytes;
        }
        data = file_buffer;
    }
    stream->encoded.len = stream->encoded_offset = 0;
    if (append_base64_lines(&stream->encoded, data, length))
        return bridge_error(error, "Gmail MIME", 0, 0, "cannot encode staged attachment");
    stream->source_offset += length;
    return 0;
}

static int read_mime_stream(void *context, size_t offset, void *buffer, size_t capacity,
                            size_t *count, BridgeError *error)
{
    MimeStream *stream = context;
    if (offset != stream->position)
        return bridge_error(error, "Gmail MIME", 0, 0, "cannot rewind outgoing message");
    *count = 0;
    uint8_t *output = buffer;
    while (*count < capacity && stream->index < stream->count) {
        const MimePiece *piece = &stream->pieces[stream->index];
        if (stream->header_offset < piece->header.len) {
            *count += copy_fragment(output + *count, capacity - *count, &piece->header,
                                    &stream->header_offset);
        } else if (stream->encoded_offset < stream->encoded.len) {
            *count += copy_fragment(output + *count, capacity - *count, &stream->encoded,
                                    &stream->encoded_offset);
        } else if (stream->source_offset < piece->length) {
            if (encode_mime_chunk(stream, piece, error))
                return -1;
        } else {
            stream->index++;
            stream->header_offset = stream->source_offset = 0;
            stream->encoded.len = stream->encoded_offset = 0;
        }
    }
    stream->position += *count;
    return 0;
}

struct MailMime {
    MimeStream stream;
};

MailMime *mail_mime_open(const char *account, const char *recipient, const char *task_id,
                         const char *text, const StagedFile *files, size_t count,
                         BridgeError *error)
{
    if (!mailbox_configured(account) || !mailbox_configured(recipient)) {
        bridge_error(error, "MIME", 0, 0, "invalid outgoing mailbox");
        return NULL;
    }
    MailMime *message = calloc(1, sizeof *message);
    Gmail view = {.account = (char *)account, .dotmail = (char *)recipient};
    if (!message || prepare_mime_stream(&view, task_id, text, files, count, &message->stream)) {
        mail_mime_close(message);
        bridge_error(error, "MIME", 0, 0, "cannot prepare outgoing message");
        return NULL;
    }
    return message;
}

size_t mail_mime_length(const MailMime *message)
{
    return message->stream.length;
}

int mail_mime_read(void *message, size_t offset, void *output, size_t capacity,
                    size_t *count, BridgeError *error)
{
    return read_mime_stream(&((MailMime *)message)->stream, offset, output, capacity, count, error);
}

void mail_mime_close(MailMime *message)
{
    if (message)
        clear_mime_stream(&message->stream);
    free(message);
}

int gmail_send_staged(Gmail *gmail, const char *task_id, const char *text,
                      const StagedFile *files, size_t count, char **sent_id, BridgeError *error)
{
    if (!count)
        return gmail_send(gmail, task_id, text, NULL, 0, sent_id, error);
    *sent_id = NULL;
    gmail->sent_ms = 0;
    MimeStream stream = {0};
    HttpResponse response = {0};
    int status = -1;
    if (prepare_mime_stream(gmail, task_id, text, files, count, &stream)) {
        bridge_error(error, "Gmail MIME", 0, 0, "cannot assemble staged message");
    } else if (!gmail_stream_request(gmail, "/messages/send", media_upload, 2, stream.length,
                                     read_mime_stream, &stream, NULL, NULL, &response, error)) {
        json_object *result = NULL;
        if (!response_object("Gmail messages.send", response.status, &response.body, &result, error)) {
            const char *id = json_string(result, "id");
            if (stream.position == stream.length && id && *id && (*sent_id = strdup(id))) {
                gmail->sent_ms = internal_date(result);
                status = 0;
            } else
                bridge_error(error, "Gmail messages.send", response.status, 0, "sent message identifier unavailable");
        }
        json_object_put(result);
    }
    response_clear(&response);
    clear_mime_stream(&stream);
    return status;
}

static int list_messages(Gmail *gmail, const char *query, const char *page_token,
                         const char *label, json_object **result, BridgeError *error)
{
    const Parameter params[] = {
        {"q", query}, {"pageToken", page_token}, {"labelIds", label},
        {"fields", "messages(id),nextPageToken,resultSizeEstimate"},
    };
    return gmail_request(gmail, "/messages", params, sizeof(params) / sizeof(params[0]),
                         NULL, 0, result, error);
}

int gmail_list(Gmail *gmail, const char *query, const char *page_token,
               json_object **result, BridgeError *error)
{
    return list_messages(gmail, query, page_token, gmail->label, result, error);
}

int gmail_list_before_filter(Gmail *gmail, const char *query, const char *page_token,
                             json_object **result, BridgeError *error)
{
    if (!query || !*query)
        return bridge_error(error, "Gmail", 0, 0, "sender query missing");
    return list_messages(gmail, query, page_token, NULL, result, error);
}

static int message_endpoint(Bytes *endpoint, const char *id)
{
    char *encoded_id = id ? http_escape(id) : NULL;
    int status = !encoded_id || append_format(endpoint, "/messages/%s", encoded_id);
    free(encoded_id);
    return status ? -1 : 0;
}

static int message_get(Gmail *gmail, const char *id, const Parameter *params,
                       size_t count, json_object **message, BridgeError *error)
{
    *message = NULL;
    BridgeError local_error = {0};
    BridgeError *reported = error ? error : &local_error;
    Bytes endpoint = {0};
    int status;
    if (message_endpoint(&endpoint, id)) {
        status = bridge_error(reported, "Gmail", 0, 0, "cannot build message URL");
    } else {
        status = gmail_request(gmail, (const char *)endpoint.data, params, count,
                               NULL, 0, message, reported);
        if (status && reported->http_status == 404)
            status = 0;
    }
    bytes_clear(&endpoint);
    return status;
}

static int get_metadata(Gmail *gmail, const char *id, json_object **message, BridgeError *error)
{
    const Parameter params[] = {
        {"format", "metadata"}, {"fields", "internalDate,labelIds,payload(headers(name,value))"},
        {"metadataHeaders", "From"}, {"metadataHeaders", "To"},
        {"metadataHeaders", "Delivered-To"}, {"metadataHeaders", "Authentication-Results"},
        {"metadataHeaders", "Message-ID"},
    };
    return message_get(gmail, id, params, sizeof(params) / sizeof(params[0]), message, error);
}

static const char *first_header(const json_object *headers, const char *name)
{
    if (!json_object_is_type(headers, json_type_array))
        return NULL;
    size_t count = json_object_array_length(headers);
    for (size_t i = 0; i < count; i++) {
        json_object *entry = json_object_array_get_idx(headers, i);
        if (equal(json_string(entry, "name"), name))
            return json_string(entry, "value");
    }
    return NULL;
}

/* RFC mail comments can contain escaped delimiters and other comments. */
static void skip_comment(Span *input)
{
    size_t depth = 1;
    advance(input, 1);
    while (input->len && depth) {
        char c = input->data[0];
        advance(input, 1);
        if (c == '\\' && input->len)
            advance(input, 1);
        else if (c == '(')
            depth++;
        else if (c == ')')
            depth--;
    }
}

static void skip_cfws(Span *input)
{
    while (input->len) {
        if (isspace((unsigned char)input->data[0]))
            advance(input, 1);
        else if (input->data[0] == '(')
            skip_comment(input);
        else
            break;
    }
}

static int mailbox_equals(Span address, const char *mailbox)
{
    int quoted = 0;
    int escaped = 0;
    for (;;) {
        if (!quoted)
            skip_cfws(&address);
        if (!address.len || !*mailbox)
            return !address.len && !*mailbox;
        unsigned char c = (unsigned char)address.data[0];
        if (tolower(c) != tolower((unsigned char)*mailbox))
            return 0;
        if (!escaped && c == '"')
            quoted = !quoted;
        escaped = quoted && !escaped && c == '\\';
        advance(&address, 1);
        mailbox++;
    }
}

typedef struct {
    size_t matching;
    size_t total;
} AddressCount;

static void count_mailbox(Span raw, const char *open, const char *close,
                          const char *mailbox, AddressCount *count)
{
    skip_cfws(&raw);
    if (!raw.len)
        return;
    count->total++;
    if (open && close) {
        Span tail = {close + 1, (size_t)(raw.data + raw.len - close - 1)};
        skip_cfws(&tail);
        if (tail.len)
            return;
        raw = (Span){open + 1, (size_t)(close - open - 1)};
    } else if (open || close) {
        return;
    }
    if (mailbox_equals(raw, mailbox))
        count->matching++;
}

static void count_addresses(const char *value, const char *mailbox, AddressCount *count)
{
    Span remaining = span(value);
    const char *start = remaining.data;
    const char *open = NULL;
    const char *close = NULL;
    int quoted = 0;
    while (remaining.len) {
        const char *position = remaining.data;
        char c = *position;
        if (!quoted && c == '(') {
            skip_comment(&remaining);
            continue;
        }
        advance(&remaining, 1);
        if (quoted && c == '\\' && remaining.len) {
            advance(&remaining, 1);
        } else if (c == '"') {
            quoted = !quoted;
        } else if (!quoted) {
            int inside_angle = open && !close;
            if (c == '<' && !open)
                open = position;
            else if (c == '>' && inside_angle)
                close = position;
            else if ((c == ',' || c == ';' || c == ':') && !inside_angle) {
                if (c != ':')
                    count_mailbox((Span){start, (size_t)(position - start)}, open, close, mailbox, count);
                start = remaining.data;
                open = close = NULL;
            }
        }
    }
    count_mailbox((Span){start, (size_t)(remaining.data - start)}, open, close, mailbox, count);
}

static AddressCount header_addresses(const json_object *headers, const char *name, const char *mailbox)
{
    AddressCount total = {0};
    if (!json_object_is_type(headers, json_type_array))
        return total;
    size_t count = json_object_array_length(headers);
    for (size_t i = 0; i < count; i++) {
        json_object *entry = json_object_array_get_idx(headers, i);
        if (equal(json_string(entry, "name"), name))
            count_addresses(json_string(entry, "value"), mailbox, &total);
    }
    return total;
}

static Span authentication_results(const json_object *entry, const char *authserv_id)
{
    if (!equal(json_string(entry, "name"), "Authentication-Results"))
        return span(NULL);
    Span value = trim(span(json_string(entry, "value")));
    if (!starts_with(value, authserv_id))
        return span(NULL);
    advance(&value, strlen(authserv_id));
    if (value.len && isspace((unsigned char)*value.data)) {
        skip_cfws(&value);
        while (value.len && isdigit((unsigned char)*value.data))
            advance(&value, 1);
        skip_cfws(&value);
    }
    if (value.len && *value.data == ';') {
        advance(&value, 1);
        return value;
    }
    return span(NULL);
}

static Span next_auth_result(Span *input)
{
    const char *start = input->data;
    int quoted = 0;
    while (input->len) {
        const char *current = input->data;
        char c = *current;
        if (!quoted && c == '(') {
            skip_comment(input);
            continue;
        }
        advance(input, 1);
        if (quoted && c == '\\' && input->len)
            advance(input, 1);
        else if (c == '"')
            quoted = !quoted;
        else if (!quoted && c == ';')
            return (Span){start, (size_t)(current - start)};
    }
    return (Span){start, (size_t)(input->data - start)};
}

static Span auth_token(Span *input)
{
    skip_cfws(input);
    if (input->len && *input->data == '"') {
        advance(input, 1);
        const char *start = input->data;
        while (input->len && *input->data != '"') {
            size_t step = *input->data == '\\' && input->len > 1 ? 2 : 1;
            advance(input, step);
        }
        Span result = {start, (size_t)(input->data - start)};
        if (input->len)
            advance(input, 1);
        return result;
    }
    const char *start = input->data;
    while (input->len && !strchr("=()\";,\\", *input->data) &&
           !isspace((unsigned char)*input->data))
        advance(input, 1);
    return (Span){start, (size_t)(input->data - start)};
}

static int consume_equal(Span *input)
{
    skip_cfws(input);
    if (!input->len || *input->data != '=')
        return 0;
    advance(input, 1);
    return 1;
}

static Span identity_domain(Span value)
{
    for (size_t i = value.len; i; i--) {
        if (value.data[i - 1] == '@') {
            advance(&value, i);
            return value;
        }
    }
    return span(NULL);
}

static int authentic_dot_domain(Span results, const char *configured_domain)
{
    Span domain = span(configured_domain);
    int dmarc = 0;
    int dkim = 0;
    while (results.len) {
        Span item = next_auth_result(&results);
        Span method = auth_token(&item);
        if (ends_with(method, "/1"))
            method.len -= 2;
        int is_dmarc = span_equal(method, span("dmarc"));
        int is_dkim = span_equal(method, span("dkim"));
        if ((!is_dmarc && !is_dkim) || !consume_equal(&item))
            continue;
        Span status = auth_token(&item);
        if (is_dmarc && span_equal(status, span("fail")))
            return -1;
        if (!span_equal(status, span("pass")))
            continue;
        Span visible = span(NULL);
        Span signer = span(NULL);
        Span identity = span(NULL);
        while (item.len) {
            Span key = auth_token(&item);
            if (!key.len) {
                if (item.len)
                    advance(&item, 1);
                continue;
            }
            if (!consume_equal(&item))
                continue;
            Span value = auth_token(&item);
            if (span_equal(key, span("header.from")))
                visible = value;
            else if (span_equal(key, span("header.d")))
                signer = value;
            else if (span_equal(key, span("header.i")))
                identity = identity_domain(value);
        }
        if (is_dmarc)
            dmarc |= span_equal(visible, domain);
        else
            dkim |= span_equal(signer.len ? signer : identity, domain);
    }
    return dmarc || dkim;
}

static int authenticated_domain(const json_object *headers, const char *authserv_id,
                                  const char *configured_domain)
{
    if (!json_object_is_type(headers, json_type_array))
        return 0;
    int passed = 0;
    size_t count = json_object_array_length(headers);
    for (size_t i = 0; i < count; i++) {
        const json_object *entry = json_object_array_get_idx(headers, i);
        int result = authentic_dot_domain(authentication_results(entry, authserv_id), configured_domain);
        if (result < 0)
            return 0;
        passed |= result;
    }
    return passed;
}

int mail_headers_authenticated(json_object *headers, const char *account,
                                 const char *sender, const char *authserv_id)
{
    if (!mailbox_configured(account) || !mailbox_configured(sender) ||
        !header_safe(authserv_id))
        return 0;
    AddressCount senders = header_addresses(headers, "From", sender);
    const char *delivery = first_header(headers, "Delivered-To");
    AddressCount recipients = {0};
    if (delivery)
        count_addresses(delivery, account, &recipients);
    else
        recipients = header_addresses(headers, "To", account);
    return senders.total == 1 && senders.matching == 1 && recipients.matching &&
           authenticated_domain(headers, authserv_id, strrchr(sender, '@') + 1);
}

int mail_sent_headers_match(json_object *headers, const char *account,
                              const char *recipient, const char *identifier)
{
    AddressCount sender = header_addresses(headers, "From", account);
    AddressCount receiver = header_addresses(headers, "To", recipient);
    const char *id = first_header(headers, "Message-ID");
    return sender.total == 1 && sender.matching == 1 && receiver.total == 1 &&
           receiver.matching == 1 && id && !strcmp(id, identifier);
}

int gmail_has_label(const json_object *entry, const char *id)
{
    json_object *labels = json_field(entry, "labelIds");
    if (!json_object_is_type(labels, json_type_array))
        return 0;
    size_t count = json_object_array_length(labels);
    for (size_t i = 0; i < count; ++i) {
        json_object *item = json_object_array_get_idx(labels, i);
        if (json_object_is_type(item, json_type_string) && !strcmp(id, json_object_get_string(item)) &&
            strlen(id) == (size_t)json_object_get_string_len(item))
            return 1;
    }
    return 0;
}

static int excluded_reply(const json_object *message)
{
    json_object *labels = json_field(message, "labelIds");
    if (!json_object_is_type(labels, json_type_array))
        return 0;
    size_t count = json_object_array_length(labels);
    for (size_t i = 0; i < count; i++) {
        json_object *item = json_object_array_get_idx(labels, i);
        if (!json_object_is_type(item, json_type_string))
            continue;
        const char *label = json_object_get_string(item);
        if (equal(label, "TRASH") || equal(label, "SPAM") || equal(label, "SENT"))
            return 1;
    }
    return 0;
}

static int inspect_message(Gmail *gmail, const char *message_id, int64_t *authenticated_received_ms,
                           int64_t *internal_ms, const char *label, BridgeError *error)
{
    *authenticated_received_ms = 0;
    if (internal_ms)
        *internal_ms = 0;
    json_object *message = NULL;
    if (get_metadata(gmail, message_id, &message, error))
        return -1;
    if (!message)
        return 0;
    int64_t timestamp = internal_date(message);
    if (internal_ms)
        *internal_ms = timestamp;
    if (excluded_reply(message)) {
        json_object_put(message);
        return 0;
    }

    int status = 0;
    json_object *headers = json_field(json_field(message, "payload"), "headers");
    AddressCount senders = header_addresses(headers, "From", gmail->dotmail);
    const char *delivery = first_header(headers, "Delivered-To");
    AddressCount recipients = {0};
    if (delivery)
        count_addresses(delivery, gmail->account, &recipients);
    else
        recipients = header_addresses(headers, "To", gmail->account);
    if (senders.total == 1 && senders.matching == 1 && recipients.matching &&
        authenticated_domain(headers, "mx.google.com", strrchr(gmail->dotmail, '@') + 1)) {
        if (timestamp == 0)
            status = bridge_error(error, "Gmail", 0, 0, "invalid message receive time");
        else if (label && !gmail_has_label(message, label))
            status = GMAIL_LABEL_PENDING;
        else
            *authenticated_received_ms = timestamp;
    }
    json_object_put(message);
    return status;
}

int gmail_inspect_message(Gmail *gmail, const char *message_id, int64_t *authenticated_received_ms,
                          int64_t *internal_ms, BridgeError *error)
{
    return inspect_message(gmail, message_id, authenticated_received_ms, internal_ms, gmail->label, error);
}

int gmail_inspect_before_filter(Gmail *gmail, const char *message_id, int64_t *received_ms,
                               BridgeError *error)
{
    return inspect_message(gmail, message_id, received_ms, NULL, NULL, error);
}

int gmail_metadata(Gmail *gmail, const char *message_id, int64_t *authenticated_received_ms,
                   BridgeError *error)
{
    return gmail_inspect_message(gmail, message_id, authenticated_received_ms, NULL, error) < 0 ? -1 : 0;
}

int gmail_recover(Gmail *gmail, const char *task_id, char **sent_id, BridgeError *error)
{
    *sent_id = NULL;
    gmail->sent_ms = 0;
    Bytes identifier = {0};
    Bytes query = {0};
    json_object *page = NULL;
    char *next = NULL;
    int status = -1;
    if (message_identifier(gmail, task_id, &identifier) ||
        append_format(&query, "rfc822msgid:%s", (const char *)identifier.data)) {
        bridge_error(error, "Gmail", 0, 0, "cannot build sent recovery query");
        goto cleanup;
    }
    do {
        if (list_messages(gmail, (const char *)query.data, next, "SENT", &page, error))
            goto cleanup;
        free(next);
        next = NULL;
        json_object *messages = json_field(page, "messages");
        size_t count = json_object_is_type(messages, json_type_array) ? json_object_array_length(messages) : 0;
        for (size_t i = 0; i < count; i++) {
            const char *id = json_string(json_object_array_get_idx(messages, i), "id");
            if (!id || !*id)
                continue;
            json_object *message = NULL;
            if (get_metadata(gmail, id, &message, error))
                goto cleanup;
            json_object *headers = json_field(json_field(message, "payload"), "headers");
            const char *actual = first_header(headers, "Message-ID");
            int match = actual && !strcmp(actual, (const char *)identifier.data) &&
                        header_addresses(headers, "From", gmail->account).matching &&
                        header_addresses(headers, "To", gmail->dotmail).matching;
            if (match)
                gmail->sent_ms = internal_date(message);
            json_object_put(message);
            if (match) {
                *sent_id = strdup(id);
                status = *sent_id ? 0 : bridge_error(error, "Gmail", 0, 0, "cannot retain sent message id");
                goto cleanup;
            }
        }
        const char *page_token = json_string(page, "nextPageToken");
        if (page_token && *page_token && !(next = strdup(page_token))) {
            bridge_error(error, "Gmail", 0, 0, "cannot retain page token");
            goto cleanup;
        }
        json_object_put(page);
        page = NULL;
    } while (next);
    status = 0;

cleanup:
    free(next);
    json_object_put(page);
    bytes_clear(&identifier);
    bytes_clear(&query);
    return status;
}

static Span mime_parameter(const char *header, const char *name)
{
    Span fields = span(header);
    next_auth_result(&fields);
    while (fields.len) {
        Span parameter = next_auth_result(&fields);
        Span key = auth_token(&parameter);
        if (span_equal(key, span(name)) && consume_equal(&parameter))
            return auth_token(&parameter);
    }
    return span(NULL);
}

static int decode_part(const json_object *value, Bytes *decoded, BridgeError *error)
{
    const char *encoded = json_string(value, "data");
    json_object *size = json_field(value, "size");
    if (!encoded && !size)
        return bridge_error(error, "Gmail", 0, 0, "MIME part data unavailable");
    if (encoded && *encoded && bytes_base64_decode(encoded, strlen(encoded), decoded))
        return bridge_error(error, "Gmail", 0, 0, "invalid MIME part data");
    if (size) {
        int64_t expected = json_object_get_int64(size);
        if (!json_object_is_type(size, json_type_int) || expected < 0 || (uint64_t)expected != decoded->len)
            return bridge_error(error, "Gmail", 0, 0, "MIME part size differs");
    }
    return 0;
}

static int attachment_endpoint(Bytes *endpoint, const char *message_id, const char *file_id)
{
    char *message = message_id ? http_escape(message_id) : NULL;
    char *file = file_id ? http_escape(file_id) : NULL;
    int status = !message || !file || append_format(endpoint, "/messages/%s/attachments/%s", message, file);
    free(message);
    free(file);
    return status ? -1 : 0;
}

static const Parameter attachment_fields[] = {{"fields", "data,size"}};

static int fetch_encoded_attachment(Gmail *gmail, const char *message_id, const char *file_id,
                                    Bytes *decoded, BridgeError *error)
{
    Bytes endpoint = {0};
    json_object *result = NULL;
    int status = -1;
    if (attachment_endpoint(&endpoint, message_id, file_id)) {
        bridge_error(error, "Gmail", 0, 0, "cannot build attachment URL");
    } else if (!gmail_request(gmail, (const char *)endpoint.data, attachment_fields, 1, NULL, 0,
                              &result, error)) {
        status = decode_part(result, decoded, error);
    }
    json_object_put(result);
    bytes_clear(&endpoint);
    return status;
}

static int decode_mime_transfer(const Bytes *source, int encoding, HttpWrite write,
                                void *context, BridgeError *error);

static int append_transfer_bytes(void *output, const uint8_t *source, size_t length, BridgeError *error)
{
    if (bytes_append(output, source, length))
        return bridge_error(error, "Gmail", 0, 0, "cannot retain decoded MIME data");
    return 0;
}

int gmail_fetch_file(Gmail *gmail, const char *message_id, const Attachment *file,
                    Bytes *dest, BridgeError *error)
{
    if (file->id)
        return fetch_encoded_attachment(gmail, message_id, file->id, dest, error);
    return decode_mime_transfer(&file->content, file->transfer_encoding, append_transfer_bytes, dest, error);
}

typedef enum {
    media_object, media_first_key, media_next_key, media_key,
    media_colon, media_value, media_data, media_size, media_separator, media_done
} MediaState;

enum { member_data = 1, member_size = 2 };

typedef struct {
    Spool *file;
    const char *data_member;
    MediaState state;
    unsigned seen;
    unsigned member;
    char key[4];
    size_t key_length;
    unsigned escape;
    unsigned unicode_left;
    unsigned unicode;
    size_t size;
    unsigned bits;
    unsigned padding;
    unsigned carry;
    uint8_t output[16384];
    size_t used;
} AttachmentMedia;

static int json_whitespace(uint8_t c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int hex_value(uint8_t c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* Both the projected member names and the base64url payload are ASCII. */
static int media_json_character(AttachmentMedia *media, uint8_t input, uint8_t *value)
{
    if (media->unicode_left) {
        int digit = hex_value(input);
        if (digit < 0)
            return -1;
        media->unicode = (media->unicode << 4) | (unsigned)digit;
        if (--media->unicode_left)
            return 0;
        if (media->unicode > 127)
            return -1;
        *value = (uint8_t)media->unicode;
        return 1;
    }
    if (media->escape) {
        media->escape = 0;
        if (input == 'u') {
            media->unicode = 0;
            media->unicode_left = 4;
            return 0;
        }
        if (input != '/')
            return -1;
    } else if (input == '\\') {
        media->escape = 1;
        return 0;
    } else if (input == '"') {
        return 2;
    }
    if (input < 32 || input > 126)
        return -1;
    *value = input;
    return 1;
}

static int flush_media(AttachmentMedia *media, BridgeError *error)
{
    size_t length = media->used;
    media->used = 0;
    return length ? spool_append(media->file, media->output, length, error) : 0;
}

static int decode_media_digit(AttachmentMedia *media, uint8_t c, BridgeError *error)
{
    if (c == '=') {
        if (++media->padding <= 2)
            return 0;
    } else {
        int digit = base64_digit(c);
        if (digit >= 0 && !media->padding) {
            media->carry = (media->carry << 6) | (unsigned)digit;
            media->bits += 6;
            if (media->bits < 8)
                return 0;
            media->bits -= 8;
            media->output[media->used++] = (uint8_t)(media->carry >> media->bits);
            media->carry &= (1u << media->bits) - 1;
            if (media->used == sizeof(media->output))
                return flush_media(media, error);
            return 0;
        }
    }
    return bridge_error(error, "Gmail", 0, 0, "invalid attachment encoding");
}

static int media_separator_char(AttachmentMedia *media, uint8_t c)
{
    if (c == ',')
        media->state = media_next_key;
    else if (c == '}')
        media->state = media_done;
    else
        return -1;
    return 0;
}

static int parse_media_punctuation(AttachmentMedia *media, uint8_t c)
{
    if (json_whitespace(c)) {
        if (media->state == media_size)
            media->state = media_separator;
        return 0;
    }
    switch (media->state) {
    case media_object:
        if (c != '{')
            return -1;
        media->state = media_first_key;
        return 0;
    case media_first_key:
        if (c == '}') {
            media->state = media_done;
            return 0;
        }
        /* An object beginning with a key uses the same transition as a comma. */
        /* fall through */
    case media_next_key:
        if (c != '"')
            return -1;
        media->key_length = 0;
        media->state = media_key;
        return 0;
    case media_colon:
        if (c != ':')
            return -1;
        media->state = media_value;
        return 0;
    case media_value:
        if (media->member == member_data) {
            if (c != '"')
                return -1;
            media->state = media_data;
            return 0;
        }
        if (c < '0' || c > '9')
            return -1;
        media->state = media_size;
        media->size = c - '0';
        return 0;
    case media_size:
        if (c >= '0' && c <= '9') {
            size_t digit = (size_t)(c - '0');
            if (!media->size || media->size > (SIZE_MAX - digit) / 10)
                return -1;
            media->size = media->size * 10 + digit;
            return 0;
        }
        return media_separator_char(media, c);
    case media_separator:
        return media_separator_char(media, c);
    default:
        return -1;
    }
}

static int parse_media_string(AttachmentMedia *media, uint8_t c, BridgeError *error)
{
    uint8_t value = 0;
    int character = media_json_character(media, c, &value);
    if (!character)
        return 0;
    if (character == 1) {
        if (media->state == media_data)
            return decode_media_digit(media, value, error);
        if (media->key_length < sizeof(media->key)) {
            media->key[media->key_length++] = (char)value;
            return 0;
        }
    } else if (character == 2 && media->state == media_data) {
        if (media->bits != 6 && !media->carry &&
            (!media->padding || media->padding == media->bits / 2)) {
            media->state = media_separator;
            return 0;
        }
    } else if (character == 2) {
        Span key = {media->key, media->key_length};
        Span data = span(media->data_member);
        unsigned member = key.len == data.len && !memcmp(key.data, data.data, data.len) ? member_data :
                          (key.len == 4 && data.len == 4 && !memcmp(key.data, "size", 4) ? member_size : 0);
        if (member && !(media->seen & member)) {
            media->member = member;
            media->seen |= member;
            media->state = media_colon;
            return 0;
        }
    }
    return bridge_error(error, "Gmail", 0, 0, "invalid attachment JSON string");
}

static int receive_attachment_media(void *context, const uint8_t *data, size_t length, BridgeError *error)
{
    AttachmentMedia *media = context;
    int status = 0;
    for (size_t i = 0; !status && i < length;) {
        /* Only whole plain quartets bypass the JSON and partial-sextet states.
           The first escape, quote, padding or bad byte returns to the parser. */
        if (media->state == media_data &&
            !(media->bits | media->padding | media->escape | media->unicode_left)) {
            size_t available = (length - i) / 4;
            size_t capacity = (sizeof(media->output) - media->used) / 3;
            size_t groups = base64_decode_groups(data + i, available < capacity ? available : capacity,
                                                 media->output + media->used);
            if (groups) {
                i += groups * 4;
                media->used += groups * 3;
                if (sizeof(media->output) - media->used < 3 && flush_media(media, error))
                    return -1;
                continue;
            }
        }
        if (media->state == media_key || media->state == media_data)
            status = parse_media_string(media, data[i], error);
        else if (parse_media_punctuation(media, data[i]))
            status = bridge_error(error, "Gmail", 0, 0, "invalid attachment JSON object");
        i++;
    }
    if (flush_media(media, error))
        return -1;
    return status;
}

static int finish_attachment_media(AttachmentMedia *media, int size_known, size_t declared_size,
                                   BridgeError *error)
{
    if (media->state != media_done || (!(media->seen & member_data) &&
        (!(media->seen & member_size) || media->size != 0)))
        return bridge_error(error, "Gmail", 0, 0, "attachment response incomplete");
    size_t decoded = spool_length(media->file);
    if (((media->seen & member_size) && media->size != decoded) ||
        (size_known && declared_size != decoded))
        return bridge_error(error, "Gmail", 0, 0, "attachment length differs");
    return spool_seal(media->file, error);
}

int gmail_fetch_staged(Gmail *gmail, const char *message_id, const Attachment *file,
                      Spool *destination, BridgeError *error)
{
    if (spool_is_ready(destination))
        return 0;
    if (!file->id) {
        if (!file->transfer_encoding && file->size_known && file->size != file->content.len)
            return bridge_error(error, "Gmail", 0, 0, "inline attachment length differs");
        if (decode_mime_transfer(&file->content, file->transfer_encoding, spool_http_write,
                                 destination, error))
            return -1;
        return spool_seal(destination, error);
    }
    Bytes endpoint = {0};
    if (attachment_endpoint(&endpoint, message_id, file->id)) {
        bytes_clear(&endpoint);
        return bridge_error(error, "Gmail", 0, 0, "cannot build attachment URL");
    }
    AttachmentMedia media = {.file = destination, .data_member = "data"};
    HttpResponse response = {0};
    int status = gmail_stream_request(gmail, (const char *)endpoint.data, attachment_fields, 1,
                                      0, NULL, NULL, receive_attachment_media, &media, &response, error);
    long http_status = response.status;
    response_clear(&response);
    bytes_clear(&endpoint);
    if (status) {
        /* An attachment ID may go stale. Only a missing parent message proves removal. */
        if (http_status == 404 || http_status == 410) {
            const Parameter minimal[] = {{"format", "minimal"}, {"fields", "id"}};
            BridgeError check_error = {0};
            json_object *parent = NULL;
            int check = message_get(gmail, message_id, minimal, 2, &parent, &check_error);
            int missing = !check && !parent;
            json_object_put(parent);
            if (missing)
                return bridge_error(error, "Gmail", 404, BRIDGE_SOURCE_UNAVAILABLE,
                                    "original message unavailable");
        }
        return -1;
    }
    return finish_attachment_media(&media, file->size_known, file->size, error);
}

int mail_decode_attachment(const Attachment *file, Spool *destination, BridgeError *error)
{
    return gmail_fetch_staged(NULL, NULL, file, destination, error);
}

typedef struct {
    const json_object *plain;
    const json_object *html;
    Reply *reply;
    size_t file_capacity;
    int needs_raw;
} MimeView;

static int is_mime_file(const json_object *part)
{
    const char *filename = json_string(part, "filename");
    const char *disposition = first_header(json_field(part, "headers"), "Content-Disposition");
    Span value = span(disposition);
    return (filename && *filename) || span_equal(auth_token(&value), span("attachment"));
}

static int needs_raw_file(const json_object *part)
{
    json_object *body = json_field(part, "body");
    const char *attachment_id = json_string(body, "attachmentId");
    const char *inline_data = json_string(body, "data");
    if ((attachment_id && *attachment_id) || (inline_data && *inline_data))
        return 0;
    json_object *children = json_field(part, "parts");
    if (json_object_is_type(children, json_type_array) && json_object_array_length(children))
        return 1;
    json_object *size = json_field(body, "size");
    return !inline_data && (!json_object_is_type(size, json_type_int) || json_object_get_int64(size) != 0);
}

static int reserve_mime_file(Reply *reply, size_t *allocated, BridgeError *error)
{
    if (reply->count < *allocated)
        return 0;
    if (*allocated > SIZE_MAX / 2)
        return bridge_error(error, "Gmail", 0, 0, "cannot allocate attachment index");
    size_t capacity = *allocated ? *allocated * 2 : 4;
    if (capacity > SIZE_MAX / sizeof(Attachment))
        return bridge_error(error, "Gmail", 0, 0, "cannot allocate attachment index");
    Attachment *files = realloc(reply->files, capacity * sizeof(*files));
    if (!files)
        return bridge_error(error, "Gmail", 0, 0, "cannot allocate attachment index");
    reply->files = files;
    *allocated = capacity;
    return 0;
}

static int add_file(MimeView *view, const json_object *part, const char *filename,
                    const char *mime_type, BridgeError *error)
{
    json_object *body = json_field(part, "body");
    const char *attachment_id = json_string(body, "attachmentId");
    int needs_raw = needs_raw_file(part);
    if (reserve_mime_file(view->reply, &view->file_capacity, error))
        return -1;
    Attachment file = {0};
    file.name = attachment_name(filename, mime_type);
    if (attachment_id && *attachment_id)
        file.id = strdup(attachment_id);
    json_object *size = json_field(body, "size");
    if (json_object_is_type(size, json_type_int)) {
        int64_t length = json_object_get_int64(size);
        if (length >= 0 && (uint64_t)length <= SIZE_MAX) {
            file.size = (size_t)length;
            file.size_known = 1;
        }
    }
    int status = 0;
    if (!file.name || ((attachment_id && *attachment_id) && !file.id)) {
        status = bridge_error(error, "Gmail", 0, 0, "cannot retain attachment index entry");
    } else if (!file.id && !needs_raw) {
        status = decode_part(body, &file.content, error);
        if (!status) {
            file.size = file.content.len;
            file.size_known = 1;
        }
    }
    if (status) {
        attachment_clear(&file);
    } else {
        view->needs_raw |= needs_raw;
        view->reply->files[view->reply->count++] = file;
    }
    return status;
}

static size_t related_body(const json_object *part, const json_object *children, size_t count)
{
    const char *type = first_header(json_field(part, "headers"), "Content-Type");
    Span start = mime_parameter(type, "start");
    if (start.len) {
        for (size_t i = 0; i < count; i++) {
            json_object *item = json_object_array_get_idx(children, i);
            const char *id = first_header(json_field(item, "headers"), "Content-ID");
            if (span_equal(start, trim(span(id))))
                return i;
        }
    }
    return 0;
}

static int walk_mime(const json_object *part, MimeView *view, int eligible, BridgeError *error)
{
    const char *mime = json_string(part, "mimeType");
    if (is_mime_file(part))
        return add_file(view, part, json_string(part, "filename"), mime, error);

    const json_object *children = json_field(part, "parts");
    if (starts_with(span(mime), "multipart/") && json_object_is_type(children, json_type_array)) {
        size_t count = json_object_array_length(children);
        int related = equal(mime, "multipart/related");
        size_t main = related ? related_body(part, children, count) : 0;
        for (size_t i = 0; i < count; i++) {
            if (walk_mime(json_object_array_get_idx(children, i), view,
                          eligible && (!related || main == i), error))
                return -1;
        }
    } else if (eligible && (!mime || equal(mime, "text/plain")) && !view->plain) {
        view->plain = part;
    } else if (eligible && equal(mime, "text/html") && !view->html) {
        view->html = part;
    }
    return 0;
}

static void prepare_mime_parser(void)
{
    /* Keep the parser's buffers in RAM, including when it handles allocation failure. */
    mmap_string_set_ceil(SIZE_MAX);
    mmap_string_set_tmpdir("/dev/null");
}

static const char *raw_span(const Bytes *source, const char *start, size_t length)
{
    uintptr_t address = (uintptr_t)start;
    uintptr_t base = (uintptr_t)source->data;
    if (!start || address < base || address - base > source->len)
        return NULL;
    size_t offset = (size_t)(address - base);
    return length <= source->len - offset ? (const char *)source->data + offset : NULL;
}

static int decode_mime_transfer(const Bytes *source, int encoding, HttpWrite write,
                                void *context, BridgeError *error)
{
    if (!source->len)
        return 0;
    if (!encoding)
        return write(context, source->data, source->len, error);
    for (size_t offset = 0; offset < source->len;) {
        enum { transfer_chunk = 65536 };
        size_t remainder = source->len - offset;
        size_t length = remainder < transfer_chunk ? remainder : transfer_chunk;
        size_t consumed = 0;
        size_t decoded_size = 0;
        char *decoded = NULL;
        int rc = (length == remainder ? mailmime_part_parse : mailmime_part_parse_partial)(
            (const char *)source->data + offset, length, &consumed, encoding, &decoded, &decoded_size);
        if (rc != MAILIMF_NO_ERROR || !consumed || consumed > length || decoded_size > length) {
            if (rc == MAILIMF_NO_ERROR)
                mmap_string_unref(decoded);
            return bridge_error(error, "Gmail", 0, 0, "invalid original attachment encoding");
        }
        int status = write(context, (const uint8_t *)decoded, decoded_size, error);
        mmap_string_unref(decoded);
        if (status)
            return -1;
        offset += consumed;
    }
    return 0;
}

static int read_raw_entity(const Bytes *source, const struct mailmime *part,
                           Attachment *file, int borrow, BridgeError *error)
{
    size_t length;
    const char *start;
    int encoding = 0;
    if (part->mm_type == MAILMIME_MULTIPLE) {
        start = part->mm_mime_start;
        length = part->mm_length;
    } else {
        const struct mailmime_data *body = part->mm_body;
        if (!body || body->dt_type != MAILMIME_DATA_TEXT)
            return bridge_error(error, "Gmail", 0, 0, "original MIME part unavailable");
        start = body->dt_data.dt_text.dt_data;
        length = body->dt_data.dt_text.dt_length;
        if (body->dt_encoded && (body->dt_encoding == MAILMIME_MECHANISM_BASE64 ||
                                 body->dt_encoding == MAILMIME_MECHANISM_QUOTED_PRINTABLE))
            encoding = body->dt_encoding;
    }
    const char *content = raw_span(source, start, length);
    if (!content)
        return bridge_error(error, "Gmail", 0, 0, "invalid original MIME span");
    Bytes view = {(uint8_t *)content, length, length, (uint8_t *)content};
    if (borrow) {
        file->content = view;
        file->transfer_encoding = encoding;
        file->size_known = !encoding;
        file->size = encoding ? 0 : length;
    } else {
        if (decode_mime_transfer(&view, encoding, append_transfer_bytes, &file->content, error))
            return -1;
        file->size_known = 1;
        file->size = file->content.len;
    }
    return 0;
}

/* The parsed API and raw MIME trees follow wire order. Refuse ambiguous alignment. */
static int recover_raw_files(const json_object *full, const struct mailmime *raw,
                             const Bytes *source, Reply *reply, size_t *position,
                             BridgeError *error)
{
    if (!full || !raw)
        return bridge_error(error, "Gmail", 0, 0, "original MIME structure differs");
    if (is_mime_file(full)) {
        if (*position >= reply->count)
            return bridge_error(error, "Gmail", 0, 0, "original attachment order differs");
        Attachment *file = &reply->files[(*position)++];
        if (!needs_raw_file(full))
            return 0;
        return read_raw_entity(source, raw, file, reply->raw_source != NULL, error);
    }

    const char *mime = json_string(full, "mimeType");
    const json_object *children = json_field(full, "parts");
    if (!starts_with(span(mime), "multipart/") || !json_object_is_type(children, json_type_array))
        return 0;
    if (raw->mm_type != MAILMIME_MULTIPLE || !raw->mm_data.mm_multipart.mm_mp_list)
        return bridge_error(error, "Gmail", 0, 0, "original MIME structure differs");
    clistiter *child = clist_begin(raw->mm_data.mm_multipart.mm_mp_list);
    size_t count = json_object_array_length(children);
    for (size_t i = 0; i < count; i++) {
        if (!child)
            return bridge_error(error, "Gmail", 0, 0, "original MIME structure differs");
        if (recover_raw_files(json_object_array_get_idx(children, i), clist_content(child),
                              source, reply, position, error))
            return -1;
        child = clist_next(child);
    }
    return child ? bridge_error(error, "Gmail", 0, 0, "original MIME structure differs") : 0;
}

static int load_original_message(Gmail *gmail, const char *id, Reply *reply, Bytes *source,
                                 BridgeError *error)
{
    const Parameter params[] = {{"format", "raw"}, {"fields", "raw"}};
    if (!gmail->pool) {
        json_object *original = NULL;
        if (message_get(gmail, id, params, 2, &original, error))
            return -1;
        if (!original)
            return 0;
        const char *encoded = json_string(original, "raw");
        int invalid = !encoded || !*encoded || bytes_base64_decode(encoded, strlen(encoded), source);
        json_object_put(original);
        return invalid ? bridge_error(error, "Gmail", 0, 0, "invalid original message encoding") : 0;
    }

    Bytes endpoint = {0};
    char endpoint_buffer[256];
    bytes_use_fixed(&endpoint, endpoint_buffer, sizeof(endpoint_buffer));
    if (message_endpoint(&endpoint, id)) {
        bytes_clear(&endpoint);
        return bridge_error(error, "Gmail", 0, 0, "cannot build original message URL");
    }
    Spool *spool = spool_open(gmail->pool, NULL, SIZE_MAX, error);
    HttpResponse response = {0};
    AttachmentMedia media = {.file = spool, .data_member = "raw"};
    int status = spool ? gmail_stream_request(gmail, (const char *)endpoint.data, params, 2, 0,
                                             NULL, NULL, receive_attachment_media, &media, &response,
                                             error) : -1;
    bytes_clear(&endpoint);
    long http_status = response.status;
    response_clear(&response);
    if (status && http_status == 404) {
        spool_close(spool);
        return 0;
    }
    if (!status && !spool_length(spool))
        status = bridge_error(error, "Gmail", 0, 0, "empty original message");
    if (status || finish_attachment_media(&media, 0, 0, error) ||
        spool_read_view(spool, &reply->raw_view, error)) {
        spool_close(spool);
        return -1;
    }
    reply->raw_source = spool;
    uint8_t *data = (uint8_t *)reply->raw_view.data;
    *source = (Bytes){data, reply->raw_view.length, reply->raw_view.length, data};
    return 0;
}

static int parse_original(const Bytes *source, struct mailmime **envelope, BridgeError *error)
{
    static pthread_once_t parser_ready = PTHREAD_ONCE_INIT;
    size_t offset = 0;
    if (pthread_once(&parser_ready, prepare_mime_parser) ||
        mailmime_parse((const char *)source->data, source->len, &offset, envelope) != MAILIMF_NO_ERROR ||
        !*envelope || (*envelope)->mm_type != MAILMIME_MESSAGE)
        return bridge_error(error, "Gmail", 0, 0, "cannot parse original MIME message");
    return 0;
}

static int read_original_files(Gmail *gmail, const char *id, const json_object *full,
                               Reply *reply, BridgeError *error)
{
    Bytes source = {0};
    struct mailmime *envelope = NULL;
    int status = load_original_message(gmail, id, reply, &source, error);
    if (!status && !source.len) {
        status = bridge_error(error, "Gmail", 404, BRIDGE_SOURCE_UNAVAILABLE,
                              "original message unavailable");
    } else if (!status && !(status = parse_original(&source, &envelope, error))) {
        size_t position = 0;
        status = recover_raw_files(full, envelope->mm_data.mm_message.mm_msg_mime,
                                   &source, reply, &position, error);
        if (!status && position != reply->count)
            status = bridge_error(error, "Gmail", 0, 0, "original attachment order differs");
    }
    if (envelope)
        mailmime_free(envelope);  /* The MIME tree borrows the decoded source buffer. */
    bytes_clear(&source);
    return status;
}

static int append_text_bytes(Bytes *output, const char *text, size_t length)
{
    const char *zero;
    while (length && (zero = memchr(text, '\0', length))) {
        size_t prefix = (size_t)(zero - text);
        if (bytes_append(output, text, prefix) || append_string(output, "\xEF\xBF\xBD"))
            return -1;
        length -= prefix + 1;
        text = zero + 1;
    }
    return bytes_append(output, text, length);
}

static int to_utf8(Bytes *decoded, Span charset, Bytes *output)
{
    if (!decoded->len)
        return 0;
    if ((!charset.len || span_equal(charset, span("UTF-8")) || span_equal(charset, span("UTF8"))) &&
        !memchr(decoded->data, '\0', decoded->len) && xmlCheckUTF8(decoded->data)) {
        *output = *decoded;
        *decoded = (Bytes){0};
        return 0;
    }
    Bytes encoding = {0};
    if (bytes_append(&encoding, charset.data, charset.len)) {
        bytes_clear(&encoding);
        return -1;
    }
    iconv_t converter = iconv_open("UTF-8", charset.len ? (const char *)encoding.data : "UTF-8");
    bytes_clear(&encoding);
    if (converter == (iconv_t)-1)
        converter = iconv_open("UTF-8", "UTF-8");
    if (converter == (iconv_t)-1)
        return -1;

    char *input = (char *)decoded->data;
    size_t left = decoded->len;
    int status = 0;
    while (left) {
        char result[4096];
        char *cursor = result;
        size_t available = sizeof(result);
        size_t converted = iconv(converter, &input, &left, &cursor, &available);
        int conversion_error = errno;
        if (append_text_bytes(output, result, (size_t)(cursor - result))) {
            status = -1;
            break;
        }
        if (converted != (size_t)-1 || conversion_error == E2BIG)
            continue;
        if ((conversion_error != EILSEQ && conversion_error != EINVAL) ||
            append_string(output, "\xEF\xBF\xBD")) {
            status = -1;
            break;
        }
        if (conversion_error == EINVAL) {
            left = 0;
        } else if (left) {
            input++;
            left--;
        }
    }
    iconv_close(converter);
    return status;
}

static int gmail_quote_node(const xmlNode *node)
{
    xmlChar *classes = xmlGetProp(node, BAD_CAST "class");
    Span fields = trim(span((const char *)classes));
    int quote = 0;
    while (fields.len) {
        size_t length = 0;
        while (length < fields.len && !isspace((unsigned char)fields.data[length]))
            length++;
        Span name = {fields.data, length};
        if (span_equal(name, span("gmail_quote_container")) || span_equal(name, span("gmail_quote")) ||
            span_equal(name, span("gmail_attr"))) {
            quote = 1;
            break;
        }
        advance(&fields, length);
        fields = trim(fields);
    }
    xmlFree(classes);
    return quote;
}

static int matches_tag(const char *tag, const char *const names[], size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (equal(tag, names[i]))
            return 1;
    }
    return 0;
}

static int render_html(const xmlNode *node, Bytes *text, int *has_quote)
{
    static const char *const skipped[] = {"head", "style", "script", "template"};
    static const char *const line_breaks[] = {"div", "p", "ul", "ol", "li", "tr", "blockquote",
                                             "h1", "h2", "h3", "h4", "h5", "h6", "pre"};
    for (; node; node = node->next) {
        if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
            if (node->content && append_string(text, (const char *)node->content))
                return -1;
            continue;
        }
        if (node->type != XML_ELEMENT_NODE)
            continue;
        const char *tag = (const char *)node->name;
        if (matches_tag(tag, skipped, sizeof(skipped) / sizeof(skipped[0])))
            continue;
        if (gmail_quote_node(node)) {
            *has_quote = 1;
            continue;
        }
        if (equal(tag, "hr") || equal(tag, "br")) {
            if (append_string(text, equal(tag, "hr") ? "\n---\n" : "\n"))
                return -1;
            continue;
        }
        int block = matches_tag(tag, line_breaks, sizeof(line_breaks) / sizeof(line_breaks[0]));
        if ((block && append_string(text, "\n")) || render_html(node->children, text, has_quote) ||
            (block && append_string(text, "\n")) ||
            ((equal(tag, "td") || equal(tag, "th")) && append_string(text, " ")))
            return -1;
    }
    return 0;
}

static int html_as_text(const Bytes *html, Bytes *output, int *has_quote)
{
    static pthread_once_t xml_initialization = PTHREAD_ONCE_INIT;
    if (!html->len)
        return 0;
    if (html->len > INT_MAX)
        return -1;  /* libxml2 accepts an int input length. */
    if (pthread_once(&xml_initialization, xmlInitParser))
        return -1;
    htmlDocPtr parsed = htmlReadMemory((const char *)html->data, (int)html->len, NULL, "UTF-8",
                                      HTML_PARSE_NONET | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING |
                                      HTML_PARSE_COMPACT);
    if (!parsed)
        return -1;
    int status = render_html(xmlDocGetRootElement(parsed), output, has_quote);
    xmlFreeDoc(parsed);
    size_t start = 0;
    while (start < output->len && (output->data[start] == '\r' || output->data[start] == '\n'))
        start++;
    while (output->len > start && (output->data[output->len - 1] == '\r' ||
                                 output->data[output->len - 1] == '\n'))
        output->len--;
    if (start) {
        output->len -= start;
        memmove(output->data, output->data + start, output->len);
    }
    return status;
}

static int words_equal(Span line, const char *constant)
{
    line = trim(line);
    while (*constant && line.len) {
        if (*constant == ' ' && isspace((unsigned char)*line.data)) {
            do {
                advance(&line, 1);
            } while (line.len && isspace((unsigned char)*line.data));
        } else {
            if (tolower((unsigned char)*constant) != tolower((unsigned char)*line.data))
                return 0;
            advance(&line, 1);
        }
        constant++;
    }
    return !line.len && !*constant;
}

static int dotmail_footer(Span line)
{
    static const char *const footers[] = {
        "由 ChatGPT 中的个人助理 dot 发送。",
        "Sent by dot, your personal assistant in ChatGPT.",
        "Sent by dot your personal assistant in ChatGPT.",
        "Sent by dot, the personal assistant in ChatGPT.",
        "Sent by dot the personal assistant in ChatGPT.",
        "Sent by your personal assistant dot in ChatGPT.",
        "Sent by the personal assistant dot in ChatGPT.",
    };
    for (size_t i = 0; i < sizeof(footers) / sizeof(footers[0]); i++) {
        if (words_equal(line, footers[i]))
            return 1;
    }
    return 0;
}

static int line_break(uint8_t c)
{
    return c == '\n' || c == '\r';
}

static Span previous_line(const Bytes *text, size_t *offset)
{
    size_t end = *offset;
    if (end && text->data[end - 1] == '\n')
        end--;
    if (end && text->data[end - 1] == '\r')
        end--;
    size_t begin = end;
    while (begin && !line_break(text->data[begin - 1]))
        begin--;
    *offset = begin;
    return trim((Span){(const char *)text->data + begin, end - begin});
}

static int quote_header(Span line)
{
    if (!starts_with(line, "On ") || !ends_with(line, " wrote:"))
        return 0;
    line.len -= strlen(" wrote:");
    line = trim(line);
    if (!line.len)
        return 0;
    int angles = line.data[line.len - 1] == '>';
    size_t end = line.len - (size_t)angles;
    size_t start = end;
    while (start && (angles ? line.data[start - 1] != '<' :
                     !isspace((unsigned char)line.data[start - 1])))
        start--;
    if (start <= 3)
        return 0;
    Span prefix = trim((Span){line.data + 3, start - 3});
    if (!prefix.len || (angles ? !memchr(prefix.data, ',', prefix.len) : !ends_with(prefix, ",")))
        return 0;
    Span mailbox = {line.data + start, end - start};
    Span domain = identity_domain(mailbox);
    return domain.len && domain.len + 1 < mailbox.len &&
           memchr(mailbox.data, '@', mailbox.len) == domain.data - 1 &&
           !memchr(mailbox.data, '<', mailbox.len) && !memchr(mailbox.data, '>', mailbox.len) &&
           !memchr(mailbox.data, ' ', mailbox.len) && !memchr(mailbox.data, '\t', mailbox.len);
}

static int standard_quote_tail(const Bytes *text, size_t offset)
{
    Bytes header = {0};
    int quotes = 0;
    int valid = 1;
    while (offset < text->len) {
        size_t begin = offset;
        while (offset < text->len && !line_break(text->data[offset]))
            offset++;
        Span line = trim((Span){(const char *)text->data + begin, offset - begin});
        if (offset < text->len && text->data[offset] == '\r')
            offset++;
        if (offset < text->len && text->data[offset] == '\n')
            offset++;
        if (!line.len)
            continue;
        if (line.data[0] == '>') {
            quotes = 1;
        } else if (quotes || (!header.len && !starts_with(line, "On ")) || dotmail_footer(line) ||
                   (header.len && append_string(&header, " ")) ||
                   bytes_append(&header, line.data, line.len)) {
            valid = 0;
            break;
        }
    }
    if (valid && (header.len || quotes))
        valid = header.len && quote_header((Span){(const char *)header.data, header.len});
    bytes_clear(&header);
    return valid;
}

static void remove_dotmail_footer(Bytes *text, int has_gmail_quote)
{
    size_t marker = text->len;
    while (marker) {
        size_t after = marker;
        Span line = previous_line(text, &marker);
        if (!dotmail_footer(line) || !standard_quote_tail(text, after))
            continue;

        size_t cut = marker;
        if (!has_gmail_quote) {
            Span divider = span(NULL);
            while (cut && !divider.len)
                divider = previous_line(text, &cut);
            if (!span_equal(divider, span("---")))
                continue;
        }
        if (cut) {
            size_t blank = cut;
            if (!previous_line(text, &blank).len)
                cut = blank;
        }
        text->len = cut;
        return;
    }
}

static int finish_mime_text(Bytes *decoded, Span charset, int plain, Bytes *text, BridgeError *error)
{
    Bytes utf8 = {0};
    int status = 0;
    int has_quote = 0;
    if (to_utf8(decoded, charset, &utf8)) {
        status = bridge_error(error, "Gmail", 0, 0, "cannot decode MIME text");
        goto cleanup;
    }
    if (plain) {
        bytes_clear(text);
        *text = utf8;
        utf8 = (Bytes){0};
    } else if (html_as_text(&utf8, text, &has_quote)) {
        status = bridge_error(error, "Gmail", 0, 0, "cannot decode HTML reply");
        goto cleanup;
    }
    remove_dotmail_footer(text, has_quote);
    if (text->len && !trim((Span){(const char *)text->data, text->len}).len)
        text->len = 0;
    if (text->data)
        text->data[text->len] = 0;

cleanup:
    bytes_clear(&utf8);
    return status;
}

static void use_text_buffer(Bytes *decoded, Bytes *text, Span charset, int plain)
{
    if (plain && text->fixed && text->data == text->fixed &&
        (!charset.len || span_equal(charset, span("UTF-8")) || span_equal(charset, span("UTF8"))))
        bytes_use_fixed(decoded, text->fixed, text->cap);
}

static int read_body(Gmail *gmail, const char *message_id, const MimeView *view,
                     Bytes *text, BridgeError *error)
{
    const json_object *part = view->plain ? view->plain : view->html;
    if (!part)
        return 0;
    const json_object *body = json_field(part, "body");
    const char *attachment_id = json_string(body, "attachmentId");
    const char *type = first_header(json_field(part, "headers"), "Content-Type");
    Span charset = mime_parameter(type, "charset");
    Bytes decoded = {0};
    use_text_buffer(&decoded, text, charset, view->plain != NULL);
    int status = attachment_id && *attachment_id
                 ? fetch_encoded_attachment(gmail, message_id, attachment_id, &decoded, error)
                 : decode_part(body, &decoded, error);
    if (!status)
        status = finish_mime_text(&decoded, charset, view->plain != NULL, text, error);
    bytes_clear(&decoded);
    return status;
}

typedef struct {
    const struct mailmime *plain;
    const struct mailmime *html;
    Reply *reply;
    const Bytes *source;
    size_t allocated;
} RawMimeView;

static const char *mime_major_type(const struct mailmime_content *content)
{
    static const char *const discrete[] = {NULL, "text", "image", "audio", "video", "application"};
    const struct mailmime_type *type = content ? content->ct_type : NULL;
    if (type && type->tp_type == MAILMIME_TYPE_DISCRETE_TYPE && type->tp_data.tp_discrete_type) {
        const struct mailmime_discrete_type *value = type->tp_data.tp_discrete_type;
        if (value->dt_type > 0 && (size_t)value->dt_type < sizeof(discrete) / sizeof(discrete[0]))
            return discrete[value->dt_type];
        if (value->dt_type == MAILMIME_DISCRETE_TYPE_EXTENSION && value->dt_extension)
            return value->dt_extension;
    }
    if (type && type->tp_type == MAILMIME_TYPE_COMPOSITE_TYPE && type->tp_data.tp_composite_type) {
        const struct mailmime_composite_type *value = type->tp_data.tp_composite_type;
        if (value->ct_type == MAILMIME_COMPOSITE_TYPE_MULTIPART)
            return "multipart";
        if (value->ct_type == MAILMIME_COMPOSITE_TYPE_MESSAGE)
            return "message";
        if (value->ct_type == MAILMIME_COMPOSITE_TYPE_EXTENSION && value->ct_token)
            return value->ct_token;
    }
    return "application";
}

static const char *find_mime_parameter(clist *list, int disposition, const char *key)
{
    if (!list)
        return NULL;
    for (clistiter *item = clist_begin(list); item; item = clist_next(item)) {
        const struct mailmime_parameter *parameter = clist_content(item);
        if (disposition) {
            const struct mailmime_disposition_parm *entry = clist_content(item);
            parameter = entry && entry->pa_type == MAILMIME_DISPOSITION_PARM_PARAMETER
                        ? entry->pa_data.pa_parameter : NULL;
        }
        if (parameter && equal(parameter->pa_name, key))
            return parameter->pa_value;
    }
    return NULL;
}

static int append_mime_parameter(Bytes *output, const char *value, int encoded)
{
    if (!encoded)
        return append_string(output, value);
    for (size_t i = 0, length = strlen(value); i < length; i++) {
        uint8_t c = (uint8_t)value[i];
        if (c == '%' && length - i >= 3) {
            int hi = hex_value((uint8_t)value[i + 1]);
            int lo = hex_value((uint8_t)value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                c = (uint8_t)((hi << 4) | lo);
                i += 2;
            }
        }
        if (bytes_append(output, &c, 1))
            return -1;
    }
    return 0;
}

/* RFC 2231 filename/name parameters, including ordered mixed-encoding continuations. */
static int raw_parameter_name(clist *list, int disposition, const char *base, const char *ordinary,
                              char **result, BridgeError *error)
{
    char key[40];
    snprintf(key, sizeof(key), "%s*", base);
    const char *single = find_mime_parameter(list, disposition, key);
    Span charset = span(NULL);
    Bytes decoded = {0};
    Bytes utf8 = {0};
    int status = 0;
    for (size_t index = 0;; index++) {
        const char *value = single;
        int encoded = 1;
        if (!single) {
            snprintf(key, sizeof(key), "%s*%zu*", base, index);
            value = find_mime_parameter(list, disposition, key);
            if (!value) {
                encoded = 0;
                snprintf(key, sizeof(key), "%s*%zu", base, index);
                value = find_mime_parameter(list, disposition, key);
            }
        }
        if (!value)
            break;
        if (!index && encoded) {
            const char *first = strchr(value, '\'');
            const char *second = first ? strchr(first + 1, '\'') : NULL;
            if (second) {
                charset = (Span){value, (size_t)(first - value)};
                value = second + 1;
            }
        }
        if ((status = append_mime_parameter(&decoded, value, encoded)) || single)
            break;
    }
    if (!status && !decoded.len && ordinary && *ordinary) {
        char *phrase = NULL;
        size_t offset = 0;
        size_t length = strlen(ordinary);
        if (strstr(ordinary, "=?") &&
            mailmime_encoded_phrase_parse("UTF-8", ordinary, length, &offset, "UTF-8", &phrase) ==
                MAILIMF_NO_ERROR && offset == length && phrase)
            status = append_string(&decoded, phrase);
        else
            status = append_string(&decoded, ordinary);
        if (phrase)
            mailmime_encoded_text_free(phrase);
    }
    if (!status)
        status = to_utf8(&decoded, charset, &utf8);
    if (!status && utf8.len) {
        *result = (char *)utf8.data;
        utf8 = (Bytes){0};
    }
    bytes_clear(&decoded);
    bytes_clear(&utf8);
    return status ? bridge_error(error, "Gmail", 0, 0, "cannot retain original filename") : 0;
}

static Span content_id(const char *value)
{
    Span id = trim(span(value));
    if (id.len >= 2 && *id.data == '<' && id.data[id.len - 1] == '>') {
        advance(&id, 1);
        id.len--;
    }
    return id;
}

static clistiter *raw_related_root(const struct mailmime *part, clist *children)
{
    clistiter *first = clist_begin(children);
    Span start = content_id(mailmime_content_param_get(part->mm_content_type, "start"));
    if (!start.len)
        return first;
    for (clistiter *item = first; item; item = clist_next(item)) {
        const struct mailmime *child = clist_content(item);
        struct mailmime_single_fields fields;
        mailmime_single_fields_init(&fields, child->mm_mime_fields, child->mm_content_type);
        if (span_equal(start, content_id(fields.fld_id)))
            return item;
    }
    return first;
}

static int walk_original_mime(const struct mailmime *part, RawMimeView *view, int eligible,
                              BridgeError *error)
{
    if (!part)
        return bridge_error(error, "Gmail", 0, 0, "missing original MIME part");
    struct mailmime_single_fields fields;
    mailmime_single_fields_init(&fields, part->mm_mime_fields, part->mm_content_type);
    const struct mailmime_content *type = part->mm_content_type;
    const char *major = mime_major_type(type);
    const char *subtype = type ? type->ct_subtype : NULL;
    const struct mailmime_disposition *disposition = fields.fld_disposition;
    Attachment file = {0};
    if (raw_parameter_name(disposition ? disposition->dsp_parms : NULL, 1, "filename",
                           fields.fld_disposition_filename, &file.name, error) ||
        (!file.name && raw_parameter_name(type ? type->ct_parameters : NULL, 0, "name",
                                          fields.fld_content_name, &file.name, error)))
        return -1;
    if (file.name || (disposition && disposition->dsp_type &&
                      disposition->dsp_type->dsp_type == MAILMIME_DISPOSITION_TYPE_ATTACHMENT)) {
        if (!file.name) {
            Bytes mime = {0};
            if (!append_format(&mime, "%s/%s", major, subtype ? subtype : "octet-stream"))
                file.name = attachment_name(NULL, (const char *)mime.data);
            bytes_clear(&mime);
        }
        int status = !file.name ? bridge_error(error, "Gmail", 0, 0, "cannot name original attachment") :
                     reserve_mime_file(view->reply, &view->allocated, error);
        if (!status)
            status = read_raw_entity(view->source, part, &file, view->reply->raw_source != NULL, error);
        if (status)
            attachment_clear(&file);
        else
            view->reply->files[view->reply->count++] = file;
        return status;
    }
    if (part->mm_type == MAILMIME_MULTIPLE && part->mm_data.mm_multipart.mm_mp_list) {
        clist *children = part->mm_data.mm_multipart.mm_mp_list;
        int related = equal(subtype, "related");
        clistiter *root = related ? raw_related_root(part, children) : NULL;
        for (clistiter *item = clist_begin(children); item; item = clist_next(item)) {
            if (walk_original_mime(clist_content(item), view, eligible && (!related || root == item), error))
                return -1;
        }
    } else if (eligible && equal(major, "text")) {
        if (!view->plain && equal(subtype, "plain"))
            view->plain = part;
        if (!view->html && equal(subtype, "html"))
            view->html = part;
    }
    return 0;
}

static int parse_original_reply(Bytes *source, Reply *reply, BridgeError *error)
{
    struct mailmime *envelope = NULL;
    int status = parse_original(source, &envelope, error);
    RawMimeView view = {.reply = reply, .source = source};
    if (!status)
        status = walk_original_mime(envelope->mm_data.mm_message.mm_msg_mime, &view, 1, error);
    const struct mailmime *part = view.plain ? view.plain : view.html;
    if (!status && part) {
        Attachment body = {0};
        Bytes decoded = {0};
        const char *charset = mailmime_content_charset_get(part->mm_content_type);
        use_text_buffer(&decoded, &reply->text, span(charset), view.plain != NULL);
        status = read_raw_entity(source, part, &body, 1, error);
        if (!status)
            status = decode_mime_transfer(&body.content, body.transfer_encoding, append_transfer_bytes,
                                          &decoded, error);
        if (!status)
            status = finish_mime_text(&decoded, span(charset), view.plain != NULL, &reply->text, error);
        attachment_clear(&body);
        bytes_clear(&decoded);
    }
    if (envelope)
        mailmime_free(envelope);
    return status;
}

static int read_original_reply(Gmail *gmail, const char *id, Reply *reply, BridgeError *error)
{
    Bytes source = {0};
    int status = load_original_message(gmail, id, reply, &source, error);
    if (!status && !source.len)
        status = bridge_error(error, "Gmail", 404, BRIDGE_SOURCE_UNAVAILABLE, "original message unavailable");
    if (!status)
        status = parse_original_reply(&source, reply, error);
    bytes_clear(&source);
    return status;
}

int mail_parse_original(Spool *source, Reply *reply, BridgeError *error)
{
    if (spool_read_view(source, &reply->raw_view, error))
        return -1;
    reply->raw_source = source;
    uint8_t *data = (uint8_t *)reply->raw_view.data;
    Bytes bytes = {data, reply->raw_view.length, reply->raw_view.length, data};
    return parse_original_reply(&bytes, reply, error);
}

typedef struct {
    Bytes data;
    int overflow;
} FullResponse;

static int receive_full_message(void *context, const uint8_t *data, size_t length, BridgeError *error)
{
    enum { memory_budget = 1024 * 1024 };
    FullResponse *full = context;
    if (length > memory_budget - full->data.len) {
        full->overflow = 1;
        return bridge_error(error, "Gmail", 0, 0, "original format needed for large MIME response");
    }
    return append_transfer_bytes(&full->data, data, length, error);
}

static int get_full_reply(Gmail *gmail, const char *id, json_object **message, int *use_raw,
                          BridgeError *error)
{
    const Parameter params[] = {{"format", "full"}, {"fields", "payload"}};
    if (!gmail->pool)
        return message_get(gmail, id, params, 2, message, error);
    Bytes endpoint = {0};
    char endpoint_buffer[256];
    bytes_use_fixed(&endpoint, endpoint_buffer, sizeof(endpoint_buffer));
    if (message_endpoint(&endpoint, id)) {
        bytes_clear(&endpoint);
        return bridge_error(error, "Gmail", 0, 0, "cannot build MIME message URL");
    }
    HttpResponse response = {0};
    FullResponse full = {0};
    char small_buffer[BRIDGE_TEXT_CAPACITY];
    bytes_use_fixed(&full.data, small_buffer, sizeof(small_buffer));
    int status = gmail_stream_request(gmail, (const char *)endpoint.data, params, 2, 0, NULL, NULL,
                                      receive_full_message, &full, &response, error);
    if (full.overflow) {
        *use_raw = 1;
        status = 0;
    } else if (response.status == 404) {
        status = 0;
    } else if (!status) {
        status = response_object("Gmail messages.get full", response.status, &full.data, message, error);
    }
    bytes_clear(&full.data);
    bytes_clear(&endpoint);
    response_clear(&response);
    return status;
}

/* The FIELD mask exposes attachment names/dispositions without downloading body data. */
static int projected_attachments(const json_object *part, size_t levels, int *deeper)
{
    if (is_mime_file(part))
        return 1;
    const char *type = json_string(part, "mimeType");
    if (!starts_with(span(type), "multipart/"))
        return 0;
    if (levels == 1) {
        *deeper = 1;
        return 0;
    }
    json_object *children = json_field(part, "parts");
    size_t count = json_object_is_type(children, json_type_array) ? json_object_array_length(children) : 0;
    for (size_t i = 0; i < count; i++) {
        if (projected_attachments(json_object_array_get_idx(children, i), levels - 1, deeper))
            return 1;
    }
    return 0;
}

static int probe_original_attachments(Gmail *gmail, const char *id, int *has_files, BridgeError *error)
{
    for (size_t levels = 4;; levels *= 2) {
        Bytes query = {0};
        int status = 0;
        for (size_t i = 0; !status && i < levels; i++) {
            status = append_string(&query, i ? ",parts(" : "payload(") ||
                     append_string(&query, "mimeType,filename,headers(name,value)");
        }
        for (size_t i = 0; !status && i < levels; i++)
            status = append_string(&query, ")");
        json_object *message = NULL;
        if (status) {
            status = bridge_error(error, "Gmail", 0, 0, "cannot build MIME metadata projection");
        } else {
            const Parameter params[] = {{"format", "full"}, {"fields", (const char *)query.data}};
            status = message_get(gmail, id, params, 2, &message, error);
        }
        bytes_clear(&query);
        if (status)
            return -1;
        if (!message)
            return bridge_error(error, "Gmail", 404, BRIDGE_SOURCE_UNAVAILABLE, "original message unavailable");
        json_object *payload = json_field(message, "payload");
        if (!json_string(payload, "mimeType")) {
            json_object_put(message);
            return bridge_error(error, "Gmail", 0, 0, "invalid original MIME metadata");
        }
        int deeper = 0;
        *has_files = projected_attachments(payload, levels, &deeper);
        json_object_put(message);
        if (*has_files || !deeper)
            return 0;
        if (levels > SIZE_MAX / 2)
            return bridge_error(error, "Gmail", 0, 0, "MIME metadata projection overflows");
    }
}

int gmail_read_reply(Gmail *gmail, const char *message_id, Reply *reply, BridgeError *error)
{
    json_object *message = NULL;
    int use_raw = 0;
    int status = get_full_reply(gmail, message_id, &message, &use_raw, error);
    if (!status && use_raw) {
        status = probe_original_attachments(gmail, message_id, &use_raw, error);
        if (!status && !use_raw) {
            const Parameter params[] = {{"format", "full"}, {"fields", "payload"}};
            status = message_get(gmail, message_id, params, 2, &message, error);
        }
    }
    if (!status && use_raw) {
        status = read_original_reply(gmail, message_id, reply, error);
    } else if (!status && !message) {
        status = bridge_error(error, "Gmail", 404, BRIDGE_SOURCE_UNAVAILABLE, "original message unavailable");
    } else if (!status) {
        /* The JSON tree owns all nodes until descriptors and the preferred body are extracted. */
        MimeView view = {.reply = reply};
        const json_object *payload = json_field(message, "payload");
        status = payload ? walk_mime(payload, &view, 1, error) :
                           bridge_error(error, "Gmail", 0, 0, "missing MIME message payload");
        if (!status)
            status = read_body(gmail, message_id, &view, &reply->text, error);
        if (!status && view.needs_raw)
            status = read_original_files(gmail, message_id, payload, reply, error);
    }
    json_object_put(message);
    if (status)
        reply_clear(reply);
    return status;
}
