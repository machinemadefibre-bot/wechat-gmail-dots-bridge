#include "bridge.h"

#include <inttypes.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum {
    AES_BYTES = 16,
    STREAM_BLOCK = 32 * 1024,
    FILE_ITEM = 4,
    FILE_UPLOAD = 3,
    BOT_TIMEOUT = 15000,
    CDN_TIMEOUT = 60000,
    DEFAULT_POLL = 35000,
    POLL_GRACE = 5000,
};

static const char bot_service[] = "微信 iLink";
static const char cdn_service[] = "微信 CDN";
static const char initial_origin[] = "https://ilinkai.weixin.qq.com";
static const char cdn_base[] = "https://novac2c.cdn.weixin.qq.com/c2c/";

struct WeChat {
    char *origin;
    char *token;
    char *bot_id;
    char *owner;
    long poll_timeout;
    HttpClient bot;
    HttpClient cdn;
};

typedef struct WeChatLogin {
    HttpClient http;
    char *redirect_origin;
} WeChatLogin;

static const char *text_field(const json_object *object, const char *key)
{
    json_object *value = json_field(object, key);
    if (!json_object_is_type(value, json_type_string))
        return NULL;
    const char *text = json_object_get_string(value);
    size_t length = (size_t)json_object_get_string_len(value);
    return text && !memchr(text, 0, length) ? text : NULL;
}

static int host_character(unsigned char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '-' || ch == '.';
}

static int domain_suffix(const char *host, size_t length, const char *suffix)
{
    size_t size = strlen(suffix);
    return length > size && strncasecmp(host + length - size, suffix, size) == 0;
}

static const char *url_tail(const char *url, int cdn)
{
    static const char protocol[] = "https://";
    if (!url || strncmp(url, protocol, sizeof protocol - 1) != 0)
        return NULL;
    const char *host = url + sizeof protocol - 1;
    size_t authority = strcspn(host, "/?#");
    size_t length = authority;
    if (cdn && length > 4 && memcmp(host + length - 4, ":443", 4) == 0)
        length -= 4;
    for (size_t i = 0; i < length; ++i) {
        if (!host_character((unsigned char)host[i]))
            return NULL;
    }
    if (!domain_suffix(host, length, ".weixin.qq.com") &&
        !domain_suffix(host, length, ".wechat.com"))
        return NULL;
    const char *tail = host + authority;
    for (const unsigned char *p = (const unsigned char *)tail; *p; ++p) {
        if (*p <= ' ' || *p >= 127 || *p == '\\' || *p == '#')
            return NULL;
    }
    return tail;
}

static int token_is_safe(const char *token)
{
    if (!token || !*token)
        return 0;
    for (const unsigned char *p = (const unsigned char *)token; *p; ++p) {
        if (*p <= ' ' || *p >= 127)
            return 0;
    }
    return 1;
}

WeChat *wechat_open(json_object *config, BridgeError *error)
{
    const char *url = text_field(config, "base_url");
    const char *token = text_field(config, "bot_token");
    const char *bot_id = text_field(config, "bot_id");
    const char *owner = text_field(config, "owner");
    const char *tail = url_tail(url, 0);
    if (!tail || (*tail && strcmp(tail, "/") != 0) || !token_is_safe(token) ||
        !bot_id || !*bot_id || !owner || !*owner) {
        bridge_error(error, bot_service, 0, 0, "无效的微信授权配置");
        return NULL;
    }
    WeChat *wechat = calloc(1, sizeof *wechat);
    if (wechat) {
        wechat->origin = strndup(url, (size_t)(tail - url));
        wechat->token = strdup(token);
        wechat->bot_id = strdup(bot_id);
        wechat->owner = strdup(owner);
        wechat->poll_timeout = DEFAULT_POLL;
        if (wechat->origin && wechat->token && wechat->bot_id && wechat->owner)
            return wechat;
    }
    wechat_close(wechat);
    bridge_error(error, bot_service, 0, 0, "无法分配微信连接");
    return NULL;
}

void wechat_close(WeChat *wechat)
{
    if (!wechat)
        return;
    http_close(&wechat->bot);
    http_close(&wechat->cdn);
    if (wechat->token)
        OPENSSL_cleanse(wechat->token, strlen(wechat->token));
    free(wechat->origin);
    free(wechat->token);
    free(wechat->bot_id);
    free(wechat->owner);
    free(wechat);
}

const char *wechat_owner(const WeChat *wechat)
{
    return wechat->owner;
}

const char *wechat_bot_id(const WeChat *wechat)
{
    return wechat->bot_id;
}

const char *wechat_token(const WeChat *wechat)
{
    return wechat->token;
}

/* Consumes the new value on all paths. The parent owns it after success. */
static int put(json_object *parent, const char *key, json_object *value)
{
    if (value && json_object_object_add(parent, key, value) == 0)
        return 0;
    json_object_put(value);
    return -1;
}

static int put_text(json_object *parent, const char *key, const char *text)
{
    if (!text)
        return -1;
    size_t length = strlen(text);
    return length <= INT_MAX
        ? put(parent, key, json_object_new_string_len(text, (int)length))
        : -1;
}

static json_object *child(json_object *parent, const char *key)
{
    json_object *object = json_object_new_object();
    return put(parent, key, object) == 0 ? object : NULL;
}

static int append_text(Bytes *bytes, const char *text)
{
    return bytes_append(bytes, text, strlen(text));
}

static int header_add(struct curl_slist **headers, const char *line)
{
    struct curl_slist *next = curl_slist_append(*headers, line);
    if (!next)
        return -1;
    *headers = next;
    return 0;
}

static void header_clear(struct curl_slist *headers)
{
    for (struct curl_slist *header = headers; header; header = header->next)
        OPENSSL_cleanse(header->data, strlen(header->data));
    curl_slist_free_all(headers);
}

static int app_headers(struct curl_slist **headers)
{
    return header_add(headers, "iLink-App-Id: bot") ||
           header_add(headers, "iLink-App-ClientVersion: 196608") ? -1 : 0;
}

static int post_headers(struct curl_slist **headers, const char *token)
{
    char decimal[11];
    char uin[sizeof "X-WECHAT-UIN: " + 16] = "X-WECHAT-UIN: ";
    uint32_t random;
    if (RAND_bytes((unsigned char *)&random, (int)sizeof random) != 1)
        return -1;
    int length = snprintf(decimal, sizeof decimal, "%" PRIu32, random);
    if (length < 0 || (size_t)length >= sizeof decimal ||
        EVP_EncodeBlock((unsigned char *)uin + sizeof "X-WECHAT-UIN: " - 1,
                        (const unsigned char *)decimal, length) < 0)
        return -1;

    int status = app_headers(headers) || header_add(headers, "Content-Type: application/json") ||
                 header_add(headers, "AuthorizationType: ilink_bot_token") ||
                 header_add(headers, uin);
    if (status || !token)
        return status ? -1 : 0;

    Bytes authorization = {0};
    status = append_text(&authorization, "Authorization: Bearer ") ||
             append_text(&authorization, token) ||
             header_add(headers, (const char *)authorization.data);
    if (authorization.data)
        OPENSSL_cleanse(authorization.data, authorization.len);
    bytes_clear(&authorization);
    return status ? -1 : 0;
}

static int response_code(const json_object *response, const char *name)
{
    json_object *value = json_field(response, name);
    return json_object_is_type(value, json_type_int) ? json_object_get_int(value) : 0;
}

enum RequestPolicy { REQUEST_ALLOW_RETRY, REQUEST_SINGLE_ATTEMPT };

static int request_json(HttpClient *client, const char *url, json_object *request,
                        struct curl_slist *headers, long timeout, enum RequestPolicy policy, json_object **output,
                        BridgeError *error)
{
    HttpResponse response = {0};
    json_object *parsed = NULL;
    int status = -1;
    *output = NULL;
    size_t length = 0;
    const char *body = NULL;
    if (request) {
        body = json_object_to_json_string_length(request, JSON_C_TO_STRING_PLAIN, &length);
        if (!body)
            return bridge_error(error, bot_service, 0, 0, "无法编码微信请求");
    }
    if ((policy == REQUEST_SINGLE_ATTEMPT ? http_request_once : http_request)(
            client, request ? "POST" : "GET", url, headers, body, length, timeout, &response, error) < 0)
        goto done;
    if (response.status < 200 || response.status >= 300) {
        bridge_error(error, bot_service, response.status, 0, "微信服务返回 HTTP 错误");
        goto done;
    }
    parsed = json_parse(response.body.data, response.body.len);
    if (!json_object_is_type(parsed, json_type_object)) {
        bridge_error(error, bot_service, response.status, 0, "微信响应不是 JSON 对象");
        goto done;
    }
    int ret = response_code(parsed, "ret");
    int code = response_code(parsed, "errcode");
    if (ret || code) {
        int failure = ret == -14 || code == -14 ? -14 : (ret ? ret : code);
        bridge_error(error, bot_service, response.status, failure, "微信请求被拒绝");
        goto done;
    }
    *output = parsed;
    parsed = NULL;
    status = 0;

done:
    json_object_put(parsed);
    response_clear(&response);
    return status;
}

static int bot_post(WeChat *wechat, const char *endpoint, json_object *request, long timeout,
                    enum RequestPolicy policy, json_object **output, BridgeError *error)
{
    struct curl_slist *headers = NULL;
    Bytes url = {0};
    int status;
    *output = NULL;
    json_object *info = child(request, "base_info");
    if (!info || put_text(info, "channel_version", "3.0.0-beta-1") < 0 ||
        put_text(info, "bot_agent", "WeChatDotsBridge/1.0") < 0 ||
        append_text(&url, wechat->origin) || append_text(&url, "/ilink/bot/") ||
        append_text(&url, endpoint) || post_headers(&headers, wechat->token) < 0) {
        status = bridge_error(error, bot_service, 0, 0, "无法构造微信请求");
    } else {
        status = request_json(&wechat->bot, (const char *)url.data, request, headers, timeout,
                              policy, output, error);
    }
    header_clear(headers);
    bytes_clear(&url);
    return status;
}

WeChatLogin *wechat_login_open(BridgeError *error)
{
    WeChatLogin *login = calloc(1, sizeof *login);
    if (!login)
        bridge_error(error, bot_service, 0, 0, "无法创建微信扫码会话");
    return login;
}

void wechat_login_close(WeChatLogin *login)
{
    if (!login)
        return;
    http_close(&login->http);
    free(login->redirect_origin);
    free(login);
}

static const char *login_origin(const WeChatLogin *login)
{
    return login->redirect_origin ? login->redirect_origin : initial_origin;
}

int wechat_login_get_qr(WeChatLogin *login, json_object **result, BridgeError *error)
{
    static const char target[] = "https://ilinkai.weixin.qq.com/ilink/bot/get_bot_qrcode?bot_type=3";
    struct curl_slist *headers = NULL;
    json_object *request = json_object_new_object();
    int status;
    *result = NULL;
    if (!request || put(request, "local_token_list", json_object_new_array()) < 0 ||
        post_headers(&headers, NULL) < 0) {
        status = bridge_error(error, bot_service, 0, 0, "无法构造微信扫码请求");
    } else {
        status = request_json(&login->http, target, request, headers, BOT_TIMEOUT,
                              REQUEST_ALLOW_RETRY, result, error);
        if (status == 0) {
            free(login->redirect_origin);
            login->redirect_origin = NULL;
        }
    }
    header_clear(headers);
    json_object_put(request);
    return status;
}

static int set_login_redirect(WeChatLogin *login, const char *host, BridgeError *error)
{
    Bytes origin = {0};
    if (append_text(&origin, "https://") || append_text(&origin, host)) {
        bytes_clear(&origin);
        return bridge_error(error, bot_service, 0, 0, "无法分配微信扫码地址");
    }
    const char *tail = url_tail((const char *)origin.data, 0);
    if (!tail || *tail) {
        bytes_clear(&origin);
        return bridge_error(error, bot_service, 0, 0, "无效的微信扫码重定向地址");
    }
    free(login->redirect_origin);
    login->redirect_origin = (char *)origin.data;
    return 0;
}

int wechat_login_poll(WeChatLogin *login, const char *qr_id, const char *pin,
                      json_object **result, BridgeError *error)
{
    *result = NULL;
    if (!qr_id || !*qr_id)
        return bridge_error(error, bot_service, 0, 0, "缺少微信扫码标识");
    struct curl_slist *headers = NULL;
    Bytes url = {0};
    char *encoded_qr = http_escape(qr_id);
    char *encoded_pin = pin && *pin ? http_escape(pin) : NULL;
    int status;
    if (!encoded_qr || append_text(&url, login_origin(login)) ||
        append_text(&url, "/ilink/bot/get_qrcode_status?qrcode=") || append_text(&url, encoded_qr) ||
        (pin && *pin && (!encoded_pin || append_text(&url, "&verify_code=") ||
                         append_text(&url, encoded_pin))) ||
        app_headers(&headers) < 0) {
        status = bridge_error(error, bot_service, 0, 0, "无法构造微信扫码状态请求");
    } else {
        status = request_json(&login->http, (const char *)url.data, NULL, headers,
                              DEFAULT_POLL + POLL_GRACE, REQUEST_ALLOW_RETRY, result, error);
        if (status == 0) {
            const char *state = text_field(*result, "status");
            const char *host = text_field(*result, "redirect_host");
            if (state && strcmp(state, "scaned_but_redirect") == 0 && host && *host &&
                set_login_redirect(login, host, error) < 0) {
                json_object_put(*result);
                *result = NULL;
                status = -1;
            }
        }
    }
    if (encoded_pin)
        OPENSSL_cleanse(encoded_pin, strlen(encoded_pin));
    free(encoded_pin);
    free(encoded_qr);
    if (url.data)
        OPENSSL_cleanse(url.data, url.len);
    bytes_clear(&url);
    header_clear(headers);
    return status;
}

int wechat_login_config(const WeChatLogin *login, const json_object *binding,
                        json_object **config, BridgeError *error)
{
    *config = NULL;
    const char *state = text_field(binding, "status");
    const char *token = text_field(binding, "bot_token");
    const char *bot_id = text_field(binding, "ilink_bot_id");
    const char *owner = text_field(binding, "ilink_user_id");
    const char *url = text_field(binding, "baseurl");
    if (!url || !*url)
        url = login_origin(login);
    const char *tail = url_tail(url, 0);
    if (!state || strcmp(state, "confirmed") != 0 || !token_is_safe(token) ||
        !bot_id || !*bot_id || !owner || !*owner || !tail || (*tail && strcmp(tail, "/") != 0))
        return bridge_error(error, bot_service, 0, 0, "微信未返回有效绑定信息");
    size_t origin_length = (size_t)(tail - url);
    json_object *object = json_object_new_object();
    if (!object || put_text(object, "bot_token", token) < 0 ||
        put_text(object, "bot_id", bot_id) < 0 || put_text(object, "owner", owner) < 0 ||
        origin_length > INT_MAX ||
        put(object, "base_url", json_object_new_string_len(url, (int)origin_length)) < 0) {
        json_object_put(object);
        return bridge_error(error, bot_service, 0, 0, "无法保存微信绑定信息");
    }
    *config = object;
    return 0;
}

int wechat_notify(WeChat *wechat, BridgeError *error)
{
    json_object *request = json_object_new_object();
    if (!request)
        return bridge_error(error, bot_service, 0, 0, "无法构造微信启动通知");
    json_object *result = NULL;
    int status = bot_post(wechat, "msg/notifystart", request, BOT_TIMEOUT, REQUEST_ALLOW_RETRY, &result, error);
    json_object_put(result);
    json_object_put(request);
    return status;
}

int wechat_poll(WeChat *wechat, const char *cursor, json_object **result, BridgeError *error)
{
    *result = NULL;
    json_object *request = json_object_new_object();
    int status = !request || put_text(request, "get_updates_buf", cursor) < 0
        ? bridge_error(error, bot_service, 0, 0, "无法构造微信接收请求")
        : bot_post(wechat, "getupdates", request, wechat->poll_timeout + POLL_GRACE,
                   REQUEST_ALLOW_RETRY, result, error);
    json_object_put(request);
    if (status == 0) {
        json_object *value = json_field(*result, "longpolling_timeout_ms");
        int64_t timeout = json_object_is_type(value, json_type_int) ? json_object_get_int64(value) : 0;
        if (timeout > 0 && timeout <= LONG_MAX - POLL_GRACE)
            wechat->poll_timeout = (long)timeout;
    }
    return status;
}

static int put_item(json_object *message, json_object *item)
{
    json_object *items = json_object_new_array_ext(1);
    if (!items)
        return -1;
    json_object_get(item);
    if (json_object_array_add(items, item) < 0) {
        json_object_put(item);
        json_object_put(items);
        return -1;
    }
    return put(message, "item_list", items);
}

int wechat_send_item(WeChat *wechat, const char *context_token, const char *client_id,
                     json_object *item, BridgeError *error)
{
    json_object *request = json_object_new_object();
    json_object *message = request ? child(request, "msg") : NULL;
    json_object *result = NULL;
    int status;
    if (!message || !json_object_is_type(item, json_type_object) ||
        put_text(message, "from_user_id", "") < 0 ||
        put_text(message, "to_user_id", wechat->owner) < 0 ||
        put_text(message, "client_id", client_id) < 0 ||
        (context_token && put_text(message, "context_token", context_token) < 0) ||
        put(message, "message_type", json_object_new_int(2)) < 0 ||
        put(message, "message_state", json_object_new_int(2)) < 0 ||
        put_item(message, item) < 0) {
        status = bridge_error(error, bot_service, 0, 0, "无法构造微信消息");
    } else {
        status = bot_post(wechat, "sendmessage", request, BOT_TIMEOUT, REQUEST_SINGLE_ATTEMPT, &result, error);
    }
    json_object_put(result);
    json_object_put(request);
    return status;
}

int wechat_send_text(WeChat *wechat, const char *context_token, const char *client_id,
                     const char *text, BridgeError *error)
{
    json_object *item = json_object_new_object();
    json_object *text_item = item ? child(item, "text_item") : NULL;
    int status = !text_item || put(item, "type", json_object_new_int(1)) < 0 ||
                 put_text(text_item, "text", text) < 0
        ? bridge_error(error, bot_service, 0, 0, "无法构造微信文字")
        : wechat_send_item(wechat, context_token, client_id, item, error);
    json_object_put(item);
    return status;
}

static int cdn_url(Bytes *url, const char *operation, const char *full_url, const char *parameter,
                   const char *file_key)
{
    if (full_url && *full_url)
        return url_tail(full_url, 1) ? append_text(url, full_url) : -1;
    if (!parameter || !*parameter)
        return -1;
    char *escaped = http_escape(parameter);
    int status = !escaped || append_text(url, cdn_base) || append_text(url, operation) ||
                 append_text(url, "?encrypted_query_param=") || append_text(url, escaped) ||
                 (file_key && (append_text(url, "&filekey=") || append_text(url, file_key)));
    free(escaped);
    return status ? -1 : 0;
}

static int cdn_transfer(WeChat *wechat, const char *url, size_t upload_size,
                        WeChatRead source, void *input, WeChatWrite sink, void *output,
                        HttpResponse *response, BridgeError *error)
{
    struct curl_slist *headers = NULL;
    int status = -1;
    if (header_add(&headers, "Accept-Encoding: identity") < 0 ||
        (source && (header_add(&headers, "Content-Type: application/octet-stream") < 0 ||
                    header_add(&headers, "Expect:") < 0))) {
        bridge_error(error, cdn_service, 0, 0, "无法构造附件请求");
    } else {
        status = http_transfer(&wechat->cdn, source ? "POST" : "GET", url, headers, upload_size,
                               source, input, sink, output, CDN_TIMEOUT, response, error);
        if (response->status != 200 && (status == 0 || response->status != 0))
            status = bridge_error(error, cdn_service, response->status, 0, "附件服务返回 HTTP 错误");
    }
    curl_slist_free_all(headers);
    return status;
}

static void encode_hex(const uint8_t *data, size_t size, char *output)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < size; ++i) {
        *output++ = digits[data[i] >> 4];
        *output++ = digits[data[i] & 15];
    }
    *output = 0;
}

static int hex_digit(unsigned char value)
{
    if (value >= '0' && value <= '9')
        return value - '0';
    if (value >= 'a' && value <= 'f')
        return value - 'a' + 10;
    if (value >= 'A' && value <= 'F')
        return value - 'A' + 10;
    return -1;
}

static int decode_key(const char *encoded, uint8_t key[AES_BYTES])
{
    if (!encoded || !*encoded)
        return -1;
    Bytes decoded = {0};
    int status = bytes_base64_decode(encoded, strlen(encoded), &decoded);
    if (status == 0 && decoded.len == AES_BYTES) {
        memcpy(key, decoded.data, AES_BYTES);
    } else if (status == 0 && decoded.len == 2 * AES_BYTES) {
        for (size_t i = 0; i < AES_BYTES; ++i) {
            int high = hex_digit(decoded.data[2 * i]);
            int low = hex_digit(decoded.data[2 * i + 1]);
            if (high < 0 || low < 0) {
                status = -1;
                break;
            }
            key[i] = (uint8_t)(16 * high + low);
        }
    } else {
        status = -1;
    }
    if (decoded.data)
        OPENSSL_cleanse(decoded.data, decoded.cap);
    bytes_clear(&decoded);
    return status;
}

static int cipher_write(EVP_CIPHER_CTX *context, uint8_t *output, size_t capacity,
                        const void *input, size_t length, size_t *written)
{
    int produced = 0;
    /* EVP may write one extra block when the context holds bytes from a previous update. */
    if (capacity < AES_BYTES || length > capacity - AES_BYTES || length > INT_MAX ||
        EVP_CipherUpdate(context, output, &produced, input, (int)length) != 1 ||
        produced < 0 || (size_t)produced > length + AES_BYTES)
        return -1;
    *written = (size_t)produced;
    return 0;
}

static int cipher_end(EVP_CIPHER_CTX *context, uint8_t *output, size_t capacity, size_t *written)
{
    int last = 0;
    if (capacity < AES_BYTES || EVP_CipherFinal_ex(context, output, &last) != 1 ||
        last < 0 || last > AES_BYTES)
        return -1;
    *written = (size_t)last;
    return 0;
}

static int md5sum(const Bytes *content, uint8_t digest[EVP_MAX_MD_SIZE])
{
    if (!content || (content->len && !content->data))
        return -1;
    unsigned written = 0;
    const uint8_t *data = content->data ? content->data : (const uint8_t *)"";
    if (EVP_Digest(data, content->len, digest, &written, EVP_md5(), NULL) != 1 || written != AES_BYTES)
        return -1;
    return 0;
}

static char *file_name(const char *original)
{
    const char *fallback = "attachment.bin";
    if (!original)
        return strdup(fallback);
    for (const char *next = original; *next; ++next) {
        if (*next == '/' || *next == '\\')
            original = next + 1;
    }
    char *name = strdup(original);
    if (!name)
        return NULL;
    char *out = name;
    for (const char *next = name; *next; ++next) {
        if (*next != '\r' && *next != '\n')
            *out++ = *next;
    }
    *out = 0;
    if (*name && strcmp(name, ".") != 0 && strcmp(name, "..") != 0)
        return name;
    free(name);
    return strdup(fallback);
}

static int file_length(const json_object *file, size_t *expected)
{
    *expected = SIZE_MAX;
    const json_object *length = json_field(file, "len");
    if (!length)
        return 0;
    if (json_object_is_type(length, json_type_int)) {
        uint64_t value = json_object_get_uint64(length);
        if (json_object_get_int64(length) < 0 || value >= SIZE_MAX)
            return -1;
        *expected = (size_t)value;
        return 0;
    }
    const char *declared = text_field(file, "len");
    if (!declared)
        return -1;
    if (!*declared)
        return 0;
    size_t value = 0;
    for (const unsigned char *p = (const unsigned char *)declared; *p; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        unsigned digit = (unsigned)(*p - '0');
        if (value > (SIZE_MAX - 1 - digit) / 10)
            return -1;
        value = 10 * value + digit;
    }
    *expected = value;
    return 0;
}

static const json_object *file_item(const json_object *descriptor)
{
    const json_object *item = json_field(descriptor, "file_item");
    return response_code(descriptor, "type") == FILE_ITEM && json_object_is_type(item, json_type_object)
        ? item : NULL;
}

int wechat_file_info(const json_object *descriptor, char **name, size_t *expected, BridgeError *error)
{
    *name = NULL;
    *expected = SIZE_MAX;
    const json_object *item = file_item(descriptor);
    if (!item || file_length(item, expected) < 0)
        return bridge_error(error, cdn_service, 0, 0, "无效的微信附件描述");
    *name = file_name(text_field(item, "file_name"));
    if (!*name)
        return bridge_error(error, cdn_service, 0, 0, "无法分配附件信息");
    return 0;
}

typedef struct {
    EVP_CIPHER_CTX *cipher;
    EVP_MD_CTX *digest;
    WeChatWrite sink;
    void *context;
    const HttpResponse *response;
    size_t expected;
    size_t emitted;
} Download;

static int emit_plain(Download *download, const uint8_t *bytes, size_t count, BridgeError *error)
{
    if (!count)
        return 0;
    if (count > download->expected - download->emitted)
        return bridge_error(error, cdn_service, 0, 0, "附件长度超出声明");
    if (download->digest && EVP_DigestUpdate(download->digest, bytes, count) != 1)
        return bridge_error(error, cdn_service, 0, 0, "无法核验附件摘要");
    if (download->sink(download->context, bytes, count, error) < 0)
        return -1;
    download->emitted += count;
    return 0;
}

static int download_bytes(void *context, const uint8_t *bytes, size_t count, BridgeError *error)
{
    Download *download = context;
    if (download->response->status != 200)
        return bridge_error(error, cdn_service, download->response->status, 0, "未收到完整的附件响应");
    uint8_t plain[STREAM_BLOCK + AES_BYTES];
    while (count) {
        size_t chunk = count < STREAM_BLOCK ? count : STREAM_BLOCK;
        size_t written = 0;
        if (cipher_write(download->cipher, plain, sizeof plain, bytes, chunk, &written) < 0)
            return bridge_error(error, cdn_service, 0, 0, "无法解密微信附件");
        if (emit_plain(download, plain, written, error) < 0)
            return -1;
        bytes += chunk;
        count -= chunk;
    }
    return 0;
}

static int download_end(Download *download, const char *checksum, BridgeError *error)
{
    uint8_t last[AES_BYTES];
    size_t written = 0;
    if (cipher_end(download->cipher, last, sizeof last, &written) < 0 ||
        (download->expected != SIZE_MAX && written != download->expected - download->emitted))
        return bridge_error(error, cdn_service, 0, 0, "无法解密附件或附件长度不匹配");
    if (emit_plain(download, last, written, error) < 0)
        return -1;
    if (download->digest) {
        uint8_t digest[EVP_MAX_MD_SIZE];
        unsigned size = 0;
        if (EVP_DigestFinal_ex(download->digest, digest, &size) != 1 || size != AES_BYTES)
            return bridge_error(error, cdn_service, 0, 0, "无法核验附件摘要");
        char hex[2 * AES_BYTES + 1];
        encode_hex(digest, size, hex);
        if (strcasecmp(checksum, hex) != 0)
            return bridge_error(error, cdn_service, 0, 0, "附件摘要不匹配");
    }
    return 0;
}

int wechat_download_stream(WeChat *wechat, const json_object *descriptor, WeChatWrite sink,
                            void *context, BridgeError *error)
{
    const json_object *item = file_item(descriptor);
    const json_object *media = json_field(item, "media");
    const char *checksum = text_field(item, "md5");
    uint8_t key[AES_BYTES] = {0};
    Bytes url = {0};
    HttpResponse response = {0};
    Download download = {.sink = sink, .context = context, .response = &response};
    int status = -1;

    if (!item || !sink || file_length(item, &download.expected) < 0 ||
        decode_key(text_field(media, "aes_key"), key) < 0 ||
        cdn_url(&url, "download", text_field(media, "full_url"),
                text_field(media, "encrypt_query_param"), NULL) < 0) {
        bridge_error(error, cdn_service, 0, 0, "无效的微信附件描述");
        goto done;
    }
    download.cipher = EVP_CIPHER_CTX_new();
    if (!download.cipher ||
        EVP_CipherInit_ex(download.cipher, EVP_aes_128_ecb(), NULL, key, NULL, 0) != 1) {
        bridge_error(error, cdn_service, 0, 0, "无法初始化微信附件解密");
        goto done;
    }
    if (checksum && *checksum) {
        download.digest = EVP_MD_CTX_new();
        if (!download.digest || EVP_DigestInit_ex(download.digest, EVP_md5(), NULL) != 1) {
            bridge_error(error, cdn_service, 0, 0, "无法初始化附件摘要");
            goto done;
        }
    }
    if (cdn_transfer(wechat, (const char *)url.data, 0, NULL, NULL, download_bytes, &download,
                     &response, error) == 0)
        status = download_end(&download, checksum, error);

done:
    EVP_CIPHER_CTX_free(download.cipher);
    EVP_MD_CTX_free(download.digest);
    OPENSSL_cleanse(key, sizeof key);
    response_clear(&response);
    bytes_clear(&url);
    return status;
}

static int into_bytes(void *context, const uint8_t *data, size_t count, BridgeError *error)
{
    if (bytes_append(context, data, count) < 0)
        return bridge_error(error, cdn_service, 0, 0, "无法分配附件缓冲");
    return 0;
}

int wechat_download_file(WeChat *wechat, json_object *descriptor, Attachment *file, BridgeError *error)
{
    Attachment candidate = {0};
    size_t expected;
    if (wechat_file_info(descriptor, &candidate.name, &expected, error) < 0)
        return -1;
    int status = wechat_download_stream(wechat, descriptor, into_bytes, &candidate.content, error);
    if (status < 0) {
        attachment_clear(&candidate);
    } else {
        candidate.size = candidate.content.len;
        candidate.size_known = 1;
        *file = candidate;
    }
    return status;
}

static int upload_url(WeChat *wechat, Bytes *url, size_t plaintext, size_t ciphertext,
                      const uint8_t digest[AES_BYTES], const char *file_key, const char *hex_key,
                      BridgeError *error)
{
    json_object *request = json_object_new_object();
    json_object *result = NULL;
    char checksum[2 * AES_BYTES + 1];
    encode_hex(digest, AES_BYTES, checksum);
    int status;
    if (!request ||
        put_text(request, "filekey", file_key) < 0 ||
        put_text(request, "to_user_id", wechat->owner) < 0 ||
        put_text(request, "rawfilemd5", checksum) < 0 ||
        put_text(request, "aeskey", hex_key) < 0 ||
        put(request, "media_type", json_object_new_int(FILE_UPLOAD)) < 0 ||
        put(request, "rawsize", json_object_new_uint64(plaintext)) < 0 ||
        put(request, "filesize", json_object_new_uint64(ciphertext)) < 0 ||
        put(request, "no_need_thumb", json_object_new_boolean(1)) < 0) {
        status = bridge_error(error, bot_service, 0, 0, "无法构造微信附件上传请求");
    } else {
        status = bot_post(wechat, "getuploadurl", request, BOT_TIMEOUT, REQUEST_ALLOW_RETRY, &result, error);
        if (status == 0 && cdn_url(url, "upload", text_field(result, "upload_full_url"),
                                  text_field(result, "upload_param"), file_key) < 0)
            status = bridge_error(error, cdn_service, 0, 0, "无效的附件上传地址");
    }
    json_object_put(result);
    json_object_put(request);
    return status;
}

static json_object *attachment_item(const char *parameter, const char *hex_key,
                                    const char *filename, size_t size)
{
    char encoded[4 * ((2 * AES_BYTES + 2) / 3) + 1];
    if (EVP_EncodeBlock((unsigned char *)encoded, (const unsigned char *)hex_key, 2 * AES_BYTES) < 0)
        return NULL;
    char length[3 * sizeof size + 1];
    snprintf(length, sizeof length, "%zu", size);
    char *name = file_name(filename);
    json_object *item = json_object_new_object();
    json_object *file = item ? child(item, "file_item") : NULL;
    json_object *media = file ? child(file, "media") : NULL;
    if (!name || !media || put(item, "type", json_object_new_int(FILE_ITEM)) < 0 ||
        put_text(file, "file_name", name) < 0 || put_text(file, "len", length) < 0 ||
        put_text(media, "encrypt_query_param", parameter) < 0 ||
        put_text(media, "aes_key", encoded) < 0 ||
        put(media, "encrypt_type", json_object_new_int(1)) < 0) {
        json_object_put(item);
        item = NULL;
    }
    OPENSSL_cleanse(encoded, sizeof encoded);
    free(name);
    return item;
}

typedef struct {
    EVP_CIPHER_CTX *cipher;
    WeChatRead source;
    void *context;
    size_t input_size;
    size_t output_size;
    size_t input_offset;
    size_t output_offset;
    size_t pending_start;
    size_t pending_end;
    uint8_t pending[2 * AES_BYTES];
    int finalized;
} Upload;

static int encode_next(Upload *upload, uint8_t *output, size_t capacity, size_t *written,
                       BridgeError *error)
{
    size_t remaining = upload->input_size - upload->input_offset;
    if (!remaining) {
        if (cipher_end(upload->cipher, output, capacity, written) < 0)
            return bridge_error(error, cdn_service, 0, 0, "无法完成微信附件加密");
        upload->finalized = 1;
        return 0;
    }
    uint8_t plain[STREAM_BLOCK];
    size_t fits = capacity - AES_BYTES;
    size_t requested = fits < sizeof plain ? fits : sizeof plain;
    if (requested > remaining)
        requested = remaining;
    size_t count = 0;
    if (upload->source(upload->context, upload->input_offset, plain, requested, &count, error) < 0)
        return -1;
    if (!count || count > requested)
        return bridge_error(error, cdn_service, 0, 0, "微信上传源的实际长度不一致");
    if (cipher_write(upload->cipher, output, capacity, plain, count, written) < 0)
        return bridge_error(error, cdn_service, 0, 0, "无法加密微信附件");
    upload->input_offset += count;
    return 0;
}

static int encrypted_read(void *context, size_t offset, void *data, size_t capacity, size_t *count,
                          BridgeError *error)
{
    Upload *upload = context;
    if (offset != upload->output_offset || offset > upload->output_size)
        return bridge_error(error, cdn_service, 0, 0, "微信附件上传偏移不一致");
    size_t remaining = upload->output_size - offset;
    size_t limit = capacity < remaining ? capacity : remaining;
    uint8_t *output = data;
    size_t filled = 0;
    while (filled < limit) {
        size_t spare = limit - filled;
        if (upload->pending_start < upload->pending_end) {
            size_t ready = upload->pending_end - upload->pending_start;
            size_t copied = spare < ready ? spare : ready;
            memcpy(output + filled, upload->pending + upload->pending_start, copied);
            upload->pending_start += copied;
            filled += copied;
        } else if (upload->finalized) {
            return bridge_error(error, cdn_service, 0, 0, "微信附件密文长度不一致");
        } else if (spare < sizeof upload->pending) {
            /* A short read lets libcurl take the next block without a tiny source read. */
            if (filled)
                break;
            upload->pending_start = 0;
            if (encode_next(upload, upload->pending, sizeof upload->pending, &upload->pending_end,
                            error) < 0)
                return -1;
        } else {
            size_t written = 0;
            if (encode_next(upload, output + filled, spare, &written, error) < 0)
                return -1;
            filled += written;
        }
    }
    upload->output_offset += filled;
    *count = filled;
    return 0;
}

static int discard_body(void *context, const uint8_t *data, size_t count, BridgeError *error)
{
    (void)context;
    (void)data;
    (void)count;
    (void)error;
    return 0;
}

int wechat_prepare_stream(WeChat *wechat, const char *filename, size_t size,
                           const uint8_t digest[AES_BYTES], WeChatRead source, void *context,
                           json_object **item, BridgeError *error)
{
    *item = NULL;
    size_t padding = AES_BYTES - size % AES_BYTES;
    if (!source || !digest || size > SIZE_MAX - padding)
        return bridge_error(error, cdn_service, 0, 0, "无效的微信上传源长度或摘要");
    uint8_t key[AES_BYTES] = {0};
    uint8_t nonce[AES_BYTES];
    char hex_key[2 * AES_BYTES + 1];
    char file_key[2 * AES_BYTES + 1];
    HttpResponse response = {0};
    Bytes url = {0};
    int status = -1;
    Upload upload = {.source = source, .context = context, .input_size = size,
                     .output_size = size + padding};
    upload.cipher = EVP_CIPHER_CTX_new();
    if (RAND_bytes(key, AES_BYTES) != 1 || RAND_bytes(nonce, AES_BYTES) != 1 ||
        !upload.cipher || EVP_CipherInit_ex(upload.cipher, EVP_aes_128_ecb(), NULL, key, NULL, 1) != 1) {
        bridge_error(error, cdn_service, 0, 0, "无法加密微信附件");
        goto done;
    }
    encode_hex(key, sizeof key, hex_key);
    encode_hex(nonce, sizeof nonce, file_key);
    if (upload_url(wechat, &url, size, upload.output_size, digest, file_key, hex_key, error) < 0 ||
        cdn_transfer(wechat, (const char *)url.data, upload.output_size, encrypted_read, &upload,
                     discard_body, NULL, &response, error) < 0)
        goto done;
    if (!upload.finalized || upload.output_offset != upload.output_size ||
        upload.pending_start != upload.pending_end) {
        bridge_error(error, cdn_service, 0, 0, "微信附件上传正文未完整提交");
        goto done;
    }
    if (!response.encrypted_param || !*response.encrypted_param) {
        bridge_error(error, cdn_service, 0, 0, "附件响应缺少下载参数");
        goto done;
    }
    *item = attachment_item(response.encrypted_param, hex_key, filename, size);
    if (!*item) {
        bridge_error(error, cdn_service, 0, 0, "无法构造微信附件消息");
        goto done;
    }
    status = 0;

done:
    EVP_CIPHER_CTX_free(upload.cipher);
    OPENSSL_cleanse(key, sizeof key);
    OPENSSL_cleanse(hex_key, sizeof hex_key);
    response_clear(&response);
    bytes_clear(&url);
    return status;
}

static int from_bytes(void *context, size_t offset, void *data, size_t capacity, size_t *count,
                      BridgeError *error)
{
    const Bytes *bytes = context;
    if (offset > bytes->len)
        return bridge_error(error, cdn_service, 0, 0, "微信附件缓冲偏移无效");
    size_t remaining = bytes->len - offset;
    *count = capacity < remaining ? capacity : remaining;
    if (*count)
        memcpy(data, bytes->data + offset, *count);
    return 0;
}

int wechat_prepare_file(WeChat *wechat, const char *filename, const Bytes *content,
                        json_object **item, BridgeError *error)
{
    *item = NULL;
    uint8_t digest[EVP_MAX_MD_SIZE];
    if (md5sum(content, digest) < 0)
        return bridge_error(error, cdn_service, 0, 0, "无法计算微信附件摘要");
    return wechat_prepare_stream(wechat, filename, content->len, digest, from_bytes, (void *)content,
                                 item, error);
}
