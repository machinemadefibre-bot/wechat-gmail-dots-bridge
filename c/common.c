#include "bridge.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static atomic_int interrupted;

int bytes_reserve(Bytes *bytes, size_t size)
{
    if (size < bytes->cap)
        return 0;
    if (size == SIZE_MAX)
        return -1;
    size_t capacity = bytes->cap ? bytes->cap : 256;
    while (capacity <= size) {
        if (capacity > SIZE_MAX / 2) {
            capacity = size + 1;
            break;
        }
        capacity *= 2;
    }
    uint8_t *memory;
    if (bytes->fixed && bytes->data == bytes->fixed) {
        memory = malloc(capacity);
        if (memory && bytes->len)
            memcpy(memory, bytes->data, bytes->len);
    } else {
        memory = realloc(bytes->data, capacity);
    }
    if (!memory)
        return -1;
    bytes->data = memory;
    bytes->cap = capacity;
    return 0;
}

int bytes_append(Bytes *bytes, const void *source, size_t size)
{
    if ((size && !source) || size > SIZE_MAX - bytes->len || bytes_reserve(bytes, bytes->len + size) < 0)
        return -1;
    if (size)
        memcpy(bytes->data + bytes->len, source, size);
    bytes->len += size;
    bytes->data[bytes->len] = 0;
    return 0;
}

void bytes_clear(Bytes *bytes)
{
    if (bytes->data != bytes->fixed)
        free(bytes->data);
    *bytes = (Bytes){0};
}

void bytes_use_fixed(Bytes *bytes, void *buffer, size_t capacity)
{
    bytes_clear(bytes);
    if (buffer && capacity) {
        bytes->data = buffer;
        bytes->cap = capacity;
        bytes->fixed = buffer;
        bytes->data[0] = 0;
    }
}

int bytes_base64_encode(const void *data, size_t len, int url_safe, int padded, Bytes *dest)
{
    static const uint8_t url_digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    static const uint8_t standard_digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const uint8_t *digits = url_safe ? url_digits : standard_digits;
    size_t groups = len / 3;
    size_t remaining = len % 3;
    size_t tail = remaining ? (padded ? 4 : remaining + 1) : 0;
    if (groups > (SIZE_MAX - tail) / 4 || bytes_reserve(dest, groups * 4 + tail) < 0)
        return -1;
    const uint8_t *input = data;
    uint8_t *output = dest->data;
    for (size_t i = 0; i < groups; i++, input += 3) {
        *output++ = digits[input[0] >> 2];
        *output++ = digits[((input[0] & 3) << 4) | (input[1] >> 4)];
        *output++ = digits[((input[1] & 15) << 2) | (input[2] >> 6)];
        *output++ = digits[input[2] & 63];
    }
    if (remaining) {
        unsigned second = remaining == 2 ? input[1] : 0;
        *output++ = digits[input[0] >> 2];
        *output++ = digits[((input[0] & 3) << 4) | (second >> 4)];
        if (remaining == 2)
            *output++ = digits[(second & 15) << 2];
        else if (padded)
            *output++ = '=';
        if (padded)
            *output++ = '=';
    }
    *output = 0;
    dest->len = (size_t)(output - dest->data);
    return 0;
}

/* Zero marks a non-alphabet byte. Legitimate sextets are stored with an offset. */
static const uint8_t base64_value[256] = {
    ['A'] = 1,  ['B'] = 2,  ['C'] = 3,  ['D'] = 4,  ['E'] = 5,  ['F'] = 6,
    ['G'] = 7,  ['H'] = 8,  ['I'] = 9,  ['J'] = 10, ['K'] = 11, ['L'] = 12,
    ['M'] = 13, ['N'] = 14, ['O'] = 15, ['P'] = 16, ['Q'] = 17, ['R'] = 18,
    ['S'] = 19, ['T'] = 20, ['U'] = 21, ['V'] = 22, ['W'] = 23, ['X'] = 24,
    ['Y'] = 25, ['Z'] = 26, ['a'] = 27, ['b'] = 28, ['c'] = 29, ['d'] = 30,
    ['e'] = 31, ['f'] = 32, ['g'] = 33, ['h'] = 34, ['i'] = 35, ['j'] = 36,
    ['k'] = 37, ['l'] = 38, ['m'] = 39, ['n'] = 40, ['o'] = 41, ['p'] = 42,
    ['q'] = 43, ['r'] = 44, ['s'] = 45, ['t'] = 46, ['u'] = 47, ['v'] = 48,
    ['w'] = 49, ['x'] = 50, ['y'] = 51, ['z'] = 52, ['0'] = 53, ['1'] = 54,
    ['2'] = 55, ['3'] = 56, ['4'] = 57, ['5'] = 58, ['6'] = 59, ['7'] = 60,
    ['8'] = 61, ['9'] = 62, ['+'] = 63, ['/'] = 64, ['-'] = 63, ['_'] = 64
};

int base64_digit(uint8_t byte)
{
    return (int)base64_value[byte] - 1;
}

size_t base64_decode_groups(const uint8_t *input, size_t groups, uint8_t *output)
{
    size_t done = 0;
    while (done < groups) {
        uint32_t a = base64_value[input[0]] - 1u;
        uint32_t b = base64_value[input[1]] - 1u;
        uint32_t c = base64_value[input[2]] - 1u;
        uint32_t d = base64_value[input[3]] - 1u;
        if ((a | b | c | d) > 63u)
            break;
        uint32_t value = (a << 18) | (b << 12) | (c << 6) | d;
        *output++ = (uint8_t)(value >> 16);
        *output++ = (uint8_t)(value >> 8);
        *output++ = (uint8_t)value;
        input += 4;
        done++;
    }
    return done;
}

int bytes_base64_decode(const char *text, size_t len, Bytes *dest)
{
    if (bytes_reserve(dest, (len / 4) * 3 + 3) < 0)
        return DECODE_NO_MEMORY;
    const uint8_t *input = (const uint8_t *)text;
    size_t groups = base64_decode_groups(input, len / 4, dest->data);
    uint8_t *output = dest->data + groups * 3;
    size_t offset = groups * 4;
    size_t count = offset;
    unsigned bits = 0, value = 0, padding = 0;
    for (size_t i = offset; i < len; i++) {
        unsigned char ch = input[i];
        if (isspace(ch))
            continue;
        if (ch == '=') {
            if (++padding > 2)
                return -1;
            continue;
        }
        unsigned digit = base64_value[ch];
        if (!digit || padding)
            return -1;
        value = (value << 6) | (digit - 1);
        bits += 6;
        count++;
        if (bits >= 8) {
            bits -= 8;
            *output++ = (uint8_t)(value >> bits);
        }
    }
    if (count % 4 == 1 || (padding && (count % 4 + padding != 4)) ||
        (value & ((1u << bits) - 1)))
        return -1;
    *output = 0;
    dest->len = (size_t)(output - dest->data);
    return 0;
}

void attachment_clear(Attachment *attachment)
{
    free(attachment->name);
    free(attachment->id);
    bytes_clear(&attachment->content);
    *attachment = (Attachment){0};
}

int bridge_error(BridgeError *error, const char *service, long status, int code, const char *reason)
{
    if (error)
        *error = (BridgeError){service, status, code, reason};
    return -1;
}

json_object *json_field(const json_object *object, const char *key)
{
    json_object *value = NULL;
    return json_object_is_type(object, json_type_object) && json_object_object_get_ex(object, key, &value)
        ? value : NULL;
}

const char *json_string(const json_object *object, const char *key)
{
    json_object *value = json_field(object, key);
    return json_object_is_type(value, json_type_string) ? json_object_get_string(value) : NULL;
}

int json_decode_status(const void *data, size_t len, json_object **result, JsonStatus *details)
{
    *result = NULL;
    if (details)
        *details = (JsonStatus){0};
    if (!data || len > INT_MAX)
        return -1;
    json_tokener *tokener = json_tokener_new();
    if (!tokener)
        return DECODE_NO_MEMORY;
    json_tokener_set_flags(tokener, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    errno = 0;
    json_object *object = json_tokener_parse_ex(tokener, data, (int)len);
    int no_memory = errno == ENOMEM;
    enum json_tokener_error status = json_tokener_get_error(tokener);
    if (details)
        *details = (JsonStatus){status, json_tokener_get_parse_end(tokener)};
#if JSON_C_VERSION_NUM >= 0x001100
    no_memory |= status == json_tokener_error_memory;
#endif
    json_tokener_free(tokener);
    if (no_memory || status != json_tokener_success) {
        json_object_put(object);
        return no_memory ? DECODE_NO_MEMORY : -1;
    }
    *result = object;
    return 0;
}

int json_decode(const void *data, size_t len, json_object **result)
{
    return json_decode_status(data, len, result, NULL);
}

json_object *json_parse(const void *data, size_t len)
{
    json_object *object;
    json_decode(data, len, &object);
    return object;
}

typedef struct {
    const uint8_t *body;
    size_t upload_size;
    size_t sent;
    HttpRead read;
    void *read_context;
    HttpWrite write;
    void *write_context;
    HttpResponse *response;
    BridgeError error;
} Transfer;

static size_t receive_body(char *ptr, size_t size, size_t count, void *context)
{
    if (size && count > SIZE_MAX / size)
        return 0;
    size_t bytes = size * count;
    Transfer *transfer = context;
    if (!transfer->write)
        return bytes_append(&transfer->response->body, ptr, bytes) < 0 ? 0 : bytes;
    long status = transfer->response->status;
    if (!bytes || status < 200 || status >= 300)
        return bytes;
    return transfer->write(transfer->write_context, (const uint8_t *)ptr, bytes,
                           &transfer->error) < 0 ? 0 : bytes;
}

static size_t receive_header(char *ptr, size_t size, size_t count, void *context)
{
    if (size && count > SIZE_MAX / size)
        return 0;
    size_t bytes = size * count;
    HttpResponse *response = context;
    if (bytes > 8 && !memcmp(ptr, "HTTP/", 5)) {
        const char *end = ptr + bytes;
        const char *code = memchr(ptr + 5, ' ', bytes - 5);
        while (code && code < end && *code == ' ')
            ++code;
        response->status = 0;
        if (code && end - code >= 3 && code[0] >= '0' && code[0] <= '9' &&
            code[1] >= '0' && code[1] <= '9' && code[2] >= '0' && code[2] <= '9')
            response->status = 100L * (code[0] - '0') + 10L * (code[1] - '0') + code[2] - '0';
        free(response->encrypted_param);
        response->encrypted_param = NULL;
        return bytes;
    }
    const char name[] = "x-encrypted-param:";
    if (bytes >= sizeof name - 1 && !strncasecmp(ptr, name, sizeof name - 1)) {
        const char *begin = ptr + sizeof name - 1;
        const char *end = ptr + bytes;
        while (begin < end && isspace((unsigned char)*begin))
            ++begin;
        while (end > begin && isspace((unsigned char)end[-1]))
            --end;
        char *value = strndup(begin, (size_t)(end - begin));
        if (!value)
            return 0;
        free(response->encrypted_param);
        response->encrypted_param = value;
    }
    return bytes;
}

static int transfer_progress(void *context, curl_off_t download_total, curl_off_t download_now,
                             curl_off_t upload_total, curl_off_t upload_now)
{
    (void)context;
    (void)download_total;
    (void)download_now;
    (void)upload_total;
    (void)upload_now;
    return atomic_load_explicit(&interrupted, memory_order_relaxed);
}

static size_t read_upload(char *output, size_t size, size_t count, void *context)
{
    Transfer *transfer = context;
    if (size && count > SIZE_MAX / size)
        return CURL_READFUNC_ABORT;
    size_t available = size * count;
    size_t remaining = transfer->upload_size - transfer->sent;
    if (!available || !remaining)
        return 0;
    size_t limit = available < remaining ? available : remaining;
    size_t written = limit;
    if (transfer->read) {
        if (transfer->read(transfer->read_context, transfer->sent, output, limit, &written,
                           &transfer->error) < 0)
            return CURL_READFUNC_ABORT;
        if (!written || written > limit) {
            bridge_error(&transfer->error, "HTTPS", 0, 0, "上传源返回的长度不正确");
            return CURL_READFUNC_ABORT;
        }
    } else {
        memcpy(output, transfer->body + transfer->sent, written);
    }
    transfer->sent += written;
    return written;
}

static int no_rewind(void *context, curl_off_t offset, int origin)
{
    (void)context;
    (void)offset;
    (void)origin;
    return CURL_SEEKFUNC_FAIL;
}

static int request(HttpClient *client, const char *method, const char *url, struct curl_slist *headers,
                   const void *body, size_t len, long timeout_ms, int once,
                   HttpRead read, void *read_context, HttpWrite write, void *write_context,
                   HttpResponse *response, BridgeError *error)
{
    if (atomic_load_explicit(&interrupted, memory_order_relaxed))
        return bridge_error(error, "HTTPS", 0, 0, "服务正在停止");
    if (!client->easy)
        client->easy = curl_easy_init();
    CURL *curl = client->easy;
    if (!curl)
        return bridge_error(error, "HTTPS", 0, 0, "无法初始化 HTTPS 客户端");
    curl_off_t length = (curl_off_t)len;
    if (length < 0 || (uintmax_t)length != len || (!body && !read && len))
        return bridge_error(error, "HTTPS", 0, 0, "请求内容长度超出传输类型的范围");

    /* Reset request settings and preserve libcurl's connection, DNS and TLS caches. */
    curl_easy_reset(curl);
    if (curl_easy_setopt(curl, CURLOPT_URL, url) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https") != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_SHARE, client->share) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_CAINFO, client->ca_file) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "") != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method) != CURLE_OK)
        return bridge_error(error, "HTTPS", 0, 0, "无法配置 HTTPS 请求");
    Transfer transfer = {.body = body, .upload_size = len, .read = read, .read_context = read_context,
                         .write = write, .write_context = write_context, .response = response};
    if (once) {
        /* A second attempt must be decided by the durable task or delivery state. */
        if (strcmp(method, "POST") ||
            curl_easy_setopt(curl, CURLOPT_POST, 1L) != CURLE_OK ||
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, length) != CURLE_OK ||
            curl_easy_setopt(curl, CURLOPT_READFUNCTION, read_upload) != CURLE_OK ||
            curl_easy_setopt(curl, CURLOPT_READDATA, &transfer) != CURLE_OK ||
            curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, no_rewind) != CURLE_OK)
            return bridge_error(error, "HTTPS", 0, 0, "无法设置单次提交请求");
    } else if (body || !strcmp(method, "POST")) {
        if (curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "") != CURLE_OK ||
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, length) != CURLE_OK)
            return bridge_error(error, "HTTPS", 0, 0, "无法设置请求正文");
    }
    if (curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_body) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &transfer) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, receive_header) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, response) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, transfer_progress) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L) != CURLE_OK)
        return bridge_error(error, "HTTPS", 0, 0, "无法设置 HTTPS 接收器");

    CURLcode status = curl_easy_perform(curl);
    if (status != CURLE_OK && transfer.error.service) {
        if (error)
            *error = transfer.error;
        return -1;
    }
    if (status != CURLE_OK)
        return bridge_error(error, "HTTPS", 0, 0, curl_easy_strerror(status));
    if (curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response->status) != CURLE_OK)
        return bridge_error(error, "HTTPS", 0, 0, "无法读取 HTTPS 响应码");
    if (once && response->status >= 200 && response->status < 300 && transfer.sent != len)
        return bridge_error(error, "HTTPS", 0, 0, "成功回执缺少完整上传计数");
    return 0;
}

int http_request(HttpClient *client, const char *method, const char *url, struct curl_slist *headers,
                 const void *body, size_t len, long timeout_ms, HttpResponse *response, BridgeError *error)
{
    return request(client, method, url, headers, body, len, timeout_ms, 0, NULL, NULL, NULL, NULL, response, error);
}

int http_request_once(HttpClient *client, const char *method, const char *url, struct curl_slist *headers,
                      const void *body, size_t len, long timeout_ms, HttpResponse *response, BridgeError *error)
{
    return request(client, method, url, headers, body, len, timeout_ms, 1, NULL, NULL, NULL, NULL, response, error);
}

int http_transfer(HttpClient *client, const char *method, const char *url,
                  struct curl_slist *headers, size_t upload_size, HttpRead read, void *read_context,
                  HttpWrite write, void *write_context, long timeout_ms, HttpResponse *response,
                  BridgeError *error)
{
    return request(client, method, url, headers, NULL, upload_size, timeout_ms, read != NULL,
                   read, read_context, write, write_context, response, error);
}

void http_close(HttpClient *client)
{
    if (client->easy)
        curl_easy_cleanup(client->easy);
    client->easy = NULL;
}

void response_clear(HttpResponse *response)
{
    bytes_clear(&response->body);
    free(response->encrypted_param);
    *response = (HttpResponse){0};
}

char *http_escape(const char *value)
{
    char *escaped = curl_easy_escape(NULL, value, 0);
    char *copy = escaped ? strdup(escaped) : NULL;
    curl_free(escaped);
    return copy;
}

void http_interrupt(void)
{
    atomic_store_explicit(&interrupted, 1, memory_order_relaxed);
}
