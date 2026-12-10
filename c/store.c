#include "store.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int append_string(Bytes *bytes, const char *text)
{
    return bytes_append(bytes, text, strlen(text));
}

/* The on-disk binding and inbound keys use Python's ASCII JSON representation. */
static int ascii_json_string(Bytes *bytes, const char *text)
{
    if (append_string(bytes, "\"") < 0)
        return -1;
    const uint8_t *p = (const uint8_t *)text;
    while (*p) {
        unsigned value = *p++;
        char escaped[16];
        const char *short_escape = NULL;
        switch (value) {
        case '"': short_escape = "\\\""; break;
        case '\\': short_escape = "\\\\"; break;
        case '\b': short_escape = "\\b"; break;
        case '\f': short_escape = "\\f"; break;
        case '\n': short_escape = "\\n"; break;
        case '\r': short_escape = "\\r"; break;
        case '\t': short_escape = "\\t"; break;
        }
        if (short_escape) {
            if (append_string(bytes, short_escape) < 0)
                return -1;
        } else if (value >= 32 && value < 127) {
            if (bytes_append(bytes, p - 1, 1) < 0)
                return -1;
        } else {
            unsigned following = value < 0x80 ? 0 : value < 0xe0 ? 1 : value < 0xf0 ? 2 : 3;
            if (following)
                value &= (1u << (6 - following)) - 1;
            for (unsigned i = 0; i < following; i++) {
                if ((*p & 0xc0) != 0x80)
                    return -1;
                value = (value << 6) | (*p++ & 63);
            }
            if (value <= 0xffff) {
                snprintf(escaped, sizeof escaped, "\\u%04x", value);
            } else if (value <= 0x10ffff) {
                value -= 0x10000;
                snprintf(escaped, sizeof escaped, "\\u%04x\\u%04x",
                         0xd800u + (value >> 10), 0xdc00u + (value & 1023));
            } else {
                return -1;
            }
            if (append_string(bytes, escaped) < 0)
                return -1;
        }
    }
    return append_string(bytes, "\"");
}

static int compare_keys(const void *left, const void *right)
{
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

static int ascii_sorted_json(Bytes *bytes, json_object *object);

static int ascii_sorted_object(Bytes *bytes, json_object *object)
{
    size_t count = (size_t)json_object_object_length(object);
    const char **keys = count ? malloc(count * sizeof *keys) : NULL;
    if (count && !keys)
        return -1;
    size_t index = 0;
    json_object_object_foreach(object, key, value) {
        (void)value;
        keys[index++] = key;
    }
    if (count > 1)
        qsort(keys, count, sizeof *keys, compare_keys);
    int result = append_string(bytes, "{");
    for (index = 0; result == 0 && index < count; index++) {
        if ((index && append_string(bytes, ", ") < 0) ||
            ascii_json_string(bytes, keys[index]) < 0 || append_string(bytes, ": ") < 0 ||
            ascii_sorted_json(bytes, json_field(object, keys[index])) < 0)
            result = -1;
    }
    free(keys);
    return result == 0 ? append_string(bytes, "}") : -1;
}

static int ascii_sorted_json(Bytes *bytes, json_object *object)
{
    switch (json_object_get_type(object)) {
    case json_type_object:
        return ascii_sorted_object(bytes, object);
    case json_type_array:
        if (append_string(bytes, "[") < 0)
            return -1;
        for (size_t i = 0; i < json_object_array_length(object); i++) {
            if ((i && append_string(bytes, ", ") < 0) ||
                ascii_sorted_json(bytes, json_object_array_get_idx(object, i)) < 0)
                return -1;
        }
        return append_string(bytes, "]");
    case json_type_string:
        return ascii_json_string(bytes, json_object_get_string(object));
    default:
        return append_string(bytes, json_object_to_json_string_ext(object, JSON_C_TO_STRING_PLAIN));
    }
}

static void hex(const uint8_t *input, size_t len, char *output)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        *output++ = digits[input[i] >> 4];
        *output++ = digits[input[i] & 15];
    }
    *output = 0;
}

static int digest_bytes(const Bytes *serialized, char output[65])
{
    uint8_t digest[32];
    unsigned len = 0;
    if (!EVP_Digest(serialized->data, serialized->len, digest, &len, EVP_sha256(), NULL) ||
        len != sizeof digest)
        return -1;
    hex(digest, sizeof digest, output);
    return 0;
}

static int tuple_digest(const char *const *values, size_t count, char output[65])
{
    Bytes serialized = {0};
    int result = append_string(&serialized, "[");
    for (size_t i = 0; result == 0 && i < count; i++) {
        if ((i && append_string(&serialized, ", ") < 0) ||
            ascii_json_string(&serialized, values[i]) < 0)
            result = -1;
    }
    if (result == 0 && append_string(&serialized, "]") == 0)
        result = digest_bytes(&serialized, output);
    else
        result = -1;
    bytes_clear(&serialized);
    return result;
}

static char *lowercase(const char *text)
{
    char *copy = strdup(text);
    if (copy) {
        for (char *p = copy; *p; p++)
            *p = (char)tolower((unsigned char)*p);
    }
    return copy;
}

int store_binding(const char *gmail, const char *dotmail, const char *owner, char digest[65])
{
    char *account = lowercase(gmail);
    char *dot = lowercase(dotmail);
    const char *values[] = {account, dot, owner};
    int rc = account && dot ? tuple_digest(values, 3, digest) : -1;
    free(account);
    free(dot);
    return rc;
}

int store_transport(const WeChat *wechat, char digest[65])
{
    const char *values[] = {wechat_bot_id(wechat), wechat_token(wechat)};
    return tuple_digest(values, 2, digest);
}

static int source_digest(const WeChat *wechat, json_object *message, char output[65])
{
    const char *fields[] = {"message_id", "seq", "client_id"};
    Bytes serialized = {0};
    int result = -1;
    if (append_string(&serialized, "[") < 0 ||
        ascii_json_string(&serialized, wechat_bot_id(wechat)) < 0 ||
        append_string(&serialized, ", ") < 0)
        goto done;
    int found = 0;
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        json_object *value = json_field(message, fields[i]);
        enum json_type type = json_object_get_type(value);
        if ((type == json_type_int && json_object_get_int64(value) != 0) ||
            (type == json_type_string && json_object_get_string_len(value) > 0)) {
            if (append_string(&serialized, "[") < 0 || ascii_json_string(&serialized, fields[i]) < 0 ||
                append_string(&serialized, ", ") < 0 ||
                ascii_json_string(&serialized, json_object_get_string(value)) < 0 ||
                append_string(&serialized, "]") < 0)
                goto done;
            found = 1;
            break;
        }
    }
    if ((!found && ascii_sorted_json(&serialized, message) < 0) || append_string(&serialized, "]") < 0)
        goto done;
    result = digest_bytes(&serialized, output);
done:
    bytes_clear(&serialized);
    return result;
}

static int client_id(const char *prefix, char *output)
{
    uint8_t uuid[16];
    if (RAND_bytes(uuid, sizeof uuid) != 1)
        return -1;
    uuid[6] = (uuid[6] & 15) | 0x40;
    uuid[8] = (uuid[8] & 63) | 0x80;
    size_t len = strlen(prefix);
    memcpy(output, prefix, len);
    hex(uuid, sizeof uuid, output + len);
    return 0;
}

static int execute(Store *store, const char *sql)
{
    return sqlite3_exec(store->db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

static int prepare(Store *store, sqlite3_stmt **stmt, const char *sql)
{
    return sqlite3_prepare_v2(store->db, sql, -1, stmt, NULL) == SQLITE_OK ? 0 : -1;
}

static int done(sqlite3_stmt *stmt, int bind_status)
{
    int rc = bind_status == SQLITE_OK ? sqlite3_step(stmt) : bind_status;
    int final = sqlite3_finalize(stmt);
    return rc == SQLITE_DONE && final == SQLITE_OK ? 0 : -1;
}

static int finish(Store *store, int result)
{
    if (result == 0 && execute(store, "COMMIT") == 0)
        return 0;
    execute(store, "ROLLBACK");
    return -1;
}

static int bind_text(sqlite3_stmt *stmt, int index, const char *value)
{
    return sqlite3_bind_text(stmt, index, value, -1, SQLITE_STATIC);
}

static int read_text(sqlite3_stmt *stmt, int column, char **out)
{
    const uint8_t *value = sqlite3_column_text(stmt, column);
    *out = value ? strdup((const char *)value) : NULL;
    return sqlite3_column_type(stmt, column) != SQLITE_NULL && !*out ? -1 : 0;
}

static int read_message(sqlite3_stmt *stmt, int column, Bytes *buffer, char **out)
{
    *out = NULL;
    if (sqlite3_column_type(stmt, column) == SQLITE_NULL)
        return 0;
    const void *text = sqlite3_column_text(stmt, column);
    int count = sqlite3_column_bytes(stmt, column);
    if (!text || count < 0 || bytes_append(buffer, text, (size_t)count) < 0)
        return -1;
    *out = (char *)buffer->data;
    return 0;
}

int store_open(Store *store, const char *path)
{
    if (sqlite3_open(path, &store->db) != SQLITE_OK || sqlite3_busy_timeout(store->db, 15000) != SQLITE_OK) {
        store_close(store);
        return -1;
    }
    return 0;
}

void store_close(Store *store)
{
    sqlite3_close(store->db);
    store->db = NULL;
}

int store_get(Store *store, const char *key, char **value)
{
    *value = NULL;
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "SELECT value FROM state WHERE key = ?") < 0)
        return -1;
    int rc = bind_text(stmt, 1, key);
    if (rc == SQLITE_OK)
        rc = sqlite3_step(stmt);
    int result = rc == SQLITE_ROW ? read_text(stmt, 0, value) : rc == SQLITE_DONE ? 0 : -1;
    sqlite3_finalize(stmt);
    return result;
}

int store_set(Store *store, const char *key, const char *value)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "INSERT INTO state VALUES (?, ?) "
                             "ON CONFLICT (key) DO UPDATE SET value = excluded.value") < 0)
        return -1;
    return done(stmt, bind_text(stmt, 1, key) | bind_text(stmt, 2, value));
}

/* Record event time in the same transaction as the corresponding task or reply. */
static int advance_timestamp(Store *store, const char *key, int64_t ms)
{
    if (ms <= 0)
        return 0;
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "INSERT INTO state(key,value) VALUES (?1,?2) "
                             "ON CONFLICT(key) DO UPDATE SET value=excluded.value "
                             "WHERE CAST(state.value AS INTEGER) < ?2") < 0)
        return -1;
    return done(stmt, bind_text(stmt, 1, key) | sqlite3_bind_int64(stmt, 2, ms));
}

static int migrated(Store *store)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "PRAGMA user_version") < 0)
        return -1;
    int version = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
    sqlite3_finalize(stmt);
    if (version == 0 && execute(store,
        "DELETE FROM outbox WHERE text IN ("
        "'已发给 Dots。','Gmail 尚未确认发信，会继续查发件箱。',"
        "'暂时没有新的 Dots 回复。','暂时没有新的 Dots 回复。仍有任务待 Gmail 确认。',"
        "'Dots 发来了邮件，请到 Gmail 查看正文或附件。',"
        "'Gmail 拒绝发送这条消息（HTTP 400）。','Gmail 拒绝发送这条消息（HTTP 404）。',"
        "'Gmail 拒绝发送这条消息（HTTP 413）。','Gmail 拒绝发送这条消息（HTTP 422）。')") < 0)
        return -1;
    if (version >= 0 && version < 2)
        return execute(store,
            "ALTER TABLE outbox ADD COLUMN gmail_id TEXT;"
            "ALTER TABLE outbox ADD COLUMN filename TEXT;"
            "ALTER TABLE outbox ADD COLUMN file_position INTEGER;"
            "ALTER TABLE outbox ADD COLUMN prepared TEXT;"
            "ALTER TABLE outbox ADD COLUMN retry_at REAL NOT NULL DEFAULT 0;"
            "ALTER TABLE outbox ADD COLUMN attempts INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE outbox ADD COLUMN rejected_context TEXT;"
            "CREATE INDEX IF NOT EXISTS outbox_mail_sequence ON outbox(gmail_id, sequence);"
            "PRAGMA user_version = 2");
    return version >= 0 ? 0 : -1;
}

int store_initialize(Store *store, const char *transport, int64_t now_ms)
{
    if (execute(store, "PRAGMA journal_mode=WAL") < 0 || execute(store, "BEGIN IMMEDIATE") < 0)
        return -1;
    int result = execute(store,
        "CREATE TABLE IF NOT EXISTS state(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS wx_inbound(source TEXT PRIMARY KEY);"
        "CREATE TABLE IF NOT EXISTS tasks(id TEXT PRIMARY KEY,text TEXT,status TEXT NOT NULL,"
        "gmail_id TEXT UNIQUE,recheck_at REAL NOT NULL DEFAULT 0,checks INTEGER NOT NULL DEFAULT 0);"
        "CREATE TRIGGER IF NOT EXISTS bridge_attempt_done AFTER UPDATE OF status ON tasks "
        "WHEN OLD.status='unknown' AND NEW.status<>'unknown' BEGIN "
        "DELETE FROM state WHERE key='mail_attempt:'||NEW.id; END;"
        "CREATE TABLE IF NOT EXISTS gmail_replies(id TEXT PRIMARY KEY);"
        "CREATE TABLE IF NOT EXISTS mail_sources(source_id TEXT PRIMARY KEY,spool_key TEXT NOT NULL);"
        "CREATE INDEX IF NOT EXISTS bridge_mail_source_key ON mail_sources(spool_key);"
        "CREATE TABLE IF NOT EXISTS staged_cleanup(key TEXT PRIMARY KEY);"
        "CREATE TABLE IF NOT EXISTS task_files(task_id TEXT NOT NULL,position INTEGER NOT NULL,"
        "descriptor TEXT NOT NULL,PRIMARY KEY(task_id,position));"
        "CREATE TABLE IF NOT EXISTS outbox(sequence INTEGER PRIMARY KEY,client_id TEXT NOT NULL UNIQUE,"
        "text TEXT NOT NULL);"
        "CREATE INDEX IF NOT EXISTS bridge_tasks_due ON tasks(status,recheck_at)");
    if (result == 0)
        result = migrated(store);

    char *value = NULL;
    if (result == 0)
        result = store_get(store, "transport", &value);
    if (result == 0 && (!value || strcmp(value, transport))) {
        if (execute(store, "DELETE FROM state WHERE key IN ('cursor','context')") < 0)
            result = -1;
        else
            result = store_set(store, "transport", transport);
    }
    free(value);
    value = NULL;
    if (result == 0)
        result = store_get(store, "mail_start_ms", &value);
    if (result == 0 && !value) {
        char *since = NULL;
        result = store_get(store, "mail_since", &since);
        int64_t milliseconds = now_ms;
        if (result == 0 && since) {
            char *end = NULL;
            errno = 0;
            double legacy_ms = strtod(since, &end) * 1000.0;
            if (errno || end == since || *end || !isfinite(legacy_ms) || legacy_ms < 1 ||
                legacy_ms >= (double)INT64_MAX)
                result = -1;
            else
                milliseconds = (int64_t)legacy_ms;
        }
        if (result == 0) {
            char number[40];
            snprintf(number, sizeof number, "%" PRId64, milliseconds);
            result = store_set(store, "mail_start_ms", number);
            if (result == 0) {
                snprintf(number, sizeof number, "%.3f", milliseconds / 1000.0);
                result = store_set(store, "mail_since", number);
            }
        }
        free(since);
    }
    free(value);
    return finish(store, result);
}

static int active(json_object *value)
{
    switch (json_object_get_type(value)) {
    case json_type_string: return json_object_get_string_len(value) != 0;
    case json_type_int: return json_object_get_int64(value) != 0;
    case json_type_double: return json_object_get_double(value) != 0;
    case json_type_boolean: return json_object_get_boolean(value);
    case json_type_array: return json_object_array_length(value) != 0;
    case json_type_object: return json_object_object_length(value) != 0;
    default: return 0;
    }
}

static int put_field(json_object *destination, json_object *source, const char *name)
{
    json_object *value = json_field(source, name);
    if (!value)
        return 0;
    json_object_get(value);
    if (json_object_object_add(destination, name, value) == 0)
        return 0;
    json_object_put(value);
    return -1;
}

static json_object *file_descriptor(json_object *item)
{
    static const char *const file_fields[] = {"file_name", "len", "md5"};
    static const char *const media_fields[] = {"aes_key", "full_url", "encrypt_query_param"};
    json_object *descriptor = json_object_new_object();
    json_object *file = json_object_new_object();
    json_object *media = json_object_new_object();
    if (!descriptor || !file || !media)
        goto fail;
    json_object *source_file = json_field(item, "file_item");
    json_object *source_media = json_field(source_file, "media");
    for (size_t i = 0; i < sizeof file_fields / sizeof file_fields[0]; i++) {
        if (put_field(file, source_file, file_fields[i]) < 0)
            goto fail;
    }
    for (size_t i = 0; i < sizeof media_fields / sizeof media_fields[0]; i++) {
        if (put_field(media, source_media, media_fields[i]) < 0)
            goto fail;
    }
    if (json_object_object_add(file, "media", media) < 0)
        goto fail;
    media = NULL;
    if (put_field(descriptor, item, "type") < 0 ||
        json_object_object_add(descriptor, "file_item", file) < 0)
        goto fail;
    return descriptor;
fail:
    json_object_put(descriptor);
    json_object_put(file);
    json_object_put(media);
    return NULL;
}

static int task_text(const Bytes *text)
{
    if (!text->len)
        return 0;
    const uint8_t *begin = text->data;
    const uint8_t *end = begin + text->len;
    while (begin < end && isspace(*begin))
        ++begin;
    while (begin < end && isspace(end[-1]))
        --end;
    static const char lookup[] = "查结果";
    size_t len = (size_t)(end - begin);
    return len && (len != sizeof lookup - 1 || memcmp(begin, lookup, len));
}

static int add_task(Store *store, json_object *message, int *queued)
{
    json_object *items = json_field(message, "item_list");
    json_object *files = json_object_new_array();
    uint8_t text_storage[BRIDGE_TEXT_CAPACITY + 1];
    Bytes text = {0};
    bytes_use_fixed(&text, text_storage, sizeof text_storage);
    sqlite3_stmt *stmt = NULL;
    int result = -1, text_items = 0, created = 0;
    if (!files)
        goto done;
    size_t item_count = json_object_is_type(items, json_type_array) ? json_object_array_length(items) : 0;
    for (size_t i = 0; i < item_count; i++) {
        json_object *item = json_object_array_get_idx(items, i);
        int type = json_object_get_int(json_field(item, "type"));
        if (type == 1) {
            json_object *part = json_field(json_field(item, "text_item"), "text");
            if (json_object_is_type(part, json_type_string)) {
                if ((text_items && bytes_append(&text, "\n", 1) < 0) ||
                    bytes_append(&text, json_object_get_string(part), json_object_get_string_len(part)) < 0)
                    goto done;
                text_items = 1;
            }
        } else if (type == 4) {
            json_object *descriptor = file_descriptor(item);
            if (!descriptor || json_object_array_add(files, descriptor) < 0) {
                json_object_put(descriptor);
                goto done;
            }
        }
    }
    size_t count = json_object_array_length(files);
    if (!count && !task_text(&text)) {
        result = 0;
        goto done;
    }
    char task[36];
    if (client_id("wx-", task) < 0 || text.len > INT_MAX ||
        prepare(store, &stmt, "INSERT INTO tasks(id,text,status) VALUES (?,?,'queued')") < 0)
        goto done;
    int status = bind_text(stmt, 1, task) |
                 sqlite3_bind_text(stmt, 2, text.data ? (const char *)text.data : "", (int)text.len, SQLITE_STATIC);
    result = status == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE ? 0 : -1;
    created = result == 0;
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (result == 0 && count) {
        if (prepare(store, &stmt, "INSERT INTO task_files VALUES (?,?,?)") < 0) {
            result = -1;
            goto done;
        }
        for (size_t i = 0; result == 0 && i < count; i++) {
            const char *descriptor = json_object_to_json_string_ext(json_object_array_get_idx(files, i),
                                                                    JSON_C_TO_STRING_PLAIN);
            int rc = bind_text(stmt, 1, task) | sqlite3_bind_int64(stmt, 2, (sqlite3_int64)i) |
                     bind_text(stmt, 3, descriptor);
            if (rc != SQLITE_OK || sqlite3_step(stmt) != SQLITE_DONE)
                result = -1;
            sqlite3_reset(stmt);
        }
    }
done:
    if (result == 0 && created)
        *queued = 1;
    sqlite3_finalize(stmt);
    bytes_clear(&text);
    json_object_put(files);
    return result;
}

static int update_context(Store *store, json_object *message, const char *source, double now)
{
    const char *token = json_string(message, "context_token");
    if (!token || !*token)
        return 0;
    json_object *value = json_field(message, "create_time_ms");
    double created = json_object_get_double(value) / 1000.0;
    if (!isfinite(created) || created <= 0 || now < created)
        created = now;
    Context previous = {0};
    int result = store_context(store, &previous);
    int use_new = !previous.token || previous.created <= created;
    context_clear(&previous);
    if (result < 0 || !use_new)
        return result;

    json_object *object = json_object_new_object();
    json_object *token_json = json_object_new_string(token);
    json_object *source_json = json_object_new_string(source);
    json_object *created_json = json_object_new_double(created);
    if (!object || !token_json || !source_json || !created_json)
        result = -1;
    if (result == 0 && json_object_object_add(object, "token", token_json) == 0)
        token_json = NULL;
    else
        result = -1;
    if (result == 0 && json_object_object_add(object, "source", source_json) == 0)
        source_json = NULL;
    else
        result = -1;
    if (result == 0 && json_object_object_add(object, "created", created_json) == 0)
        created_json = NULL;
    else
        result = -1;
    if (result == 0)
        result = store_set(store, "context", json_object_to_json_string_ext(object, JSON_C_TO_STRING_PLAIN));
    json_object_put(created_json);
    json_object_put(source_json);
    json_object_put(token_json);
    json_object_put(object);
    return result;
}

static int receive_message(Store *store, const WeChat *wechat, json_object *message, double now,
                             int *accepted, int *queued)
{
    const char *user = json_string(message, "from_user_id");
    json_object *type = json_field(message, "message_type");
    if (!user || strcmp(user, wechat_owner(wechat)) || active(json_field(message, "group_id")) ||
        (type && json_object_get_int(type) != 1) || json_object_get_int(json_field(message, "message_state")) == 1 ||
        active(json_field(message, "delete_time_ms")))
        return 0;

    char source[65];
    sqlite3_stmt *stmt = NULL;
    if (source_digest(wechat, message, source) < 0 ||
        prepare(store, &stmt, "INSERT OR IGNORE INTO wx_inbound VALUES (?)") < 0 ||
        done(stmt, bind_text(stmt, 1, source)) < 0)
        return -1;
    if (!sqlite3_changes(store->db))
        return 0;
    *accepted = 1;
    return update_context(store, message, source, now) == 0 ? add_task(store, message, queued) : -1;
}

int store_receive_tasks(Store *store, const WeChat *wechat, json_object *result,
                         double now, int *accepted, int *queued)
{
    *accepted = 0;
    *queued = 0;
    json_object *messages = json_field(result, "msgs");
    if (messages && !json_object_is_type(messages, json_type_array))
        return -1;
    const char *cursor = json_string(result, "get_updates_buf");
    char *previous = NULL;
    if (cursor && *cursor && store_get(store, "cursor", &previous) < 0)
        return -1;
    int cursor_changed = cursor && *cursor && (!previous || strcmp(cursor, previous));
    free(previous);
    size_t count = messages ? json_object_array_length(messages) : 0;
    if (!count && !cursor_changed)
        return 0;
    if (execute(store, "BEGIN IMMEDIATE") < 0)
        return -1;
    int status = 0;
    for (size_t i = 0; status == 0 && i < count; i++)
        status = receive_message(store, wechat, json_object_array_get_idx(messages, i), now, accepted, queued);
    if (status == 0 && cursor_changed)
        status = store_set(store, "cursor", cursor);
    if (finish(store, status) < 0) {
        *accepted = 0;
        *queued = 0;
        return -1;
    }
    return 0;
}

int store_receive(Store *store, const WeChat *wechat, json_object *result, double now, int *accepted)
{
    int queued = 0;
    return store_receive_tasks(store, wechat, result, now, accepted, &queued);
}

int store_next_task(Store *store, double now, Task *task, double *next_due)
{
    *next_due = INFINITY;
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt,
        "SELECT id,text,status,checks,recheck_at,(SELECT value FROM state WHERE key='mail_attempt:'||tasks.id) "
        "FROM tasks WHERE status IN ('queued','unknown') "
        "ORDER BY recheck_at>?1,CASE WHEN recheck_at>?1 THEN recheck_at ELSE 0 END,rowid LIMIT 1") < 0)
        return -1;
    int rc = sqlite3_bind_double(stmt, 1, now);
    if (rc == SQLITE_OK)
        rc = sqlite3_step(stmt);
    int result = 0;
    if (rc == SQLITE_ROW) {
        *next_due = sqlite3_column_double(stmt, 4);
        if (*next_due <= now) {
            task->checks = (unsigned)sqlite3_column_int64(stmt, 3);
            task->attempt_ms = sqlite3_column_int64(stmt, 5);
            const uint8_t *status = sqlite3_column_text(stmt, 2);
            task->unknown = status && !strcmp((const char *)status, "unknown");
            if (read_text(stmt, 0, &task->id) < 0 ||
                read_message(stmt, 1, &task->text_buffer, &task->text) < 0)
                result = -1;
        }
    } else if (rc != SQLITE_DONE) {
        result = -1;
    }
    sqlite3_finalize(stmt);
    return result;
}

void task_clear(Task *task)
{
    free(task->id);
    bytes_clear(&task->text_buffer);
    *task = (Task){0};
}

int store_task_files(Store *store, const char *task, json_object **descriptors)
{
    *descriptors = NULL;
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "SELECT descriptor FROM task_files WHERE task_id=? ORDER BY position") < 0)
        return -1;
    json_object *list = json_object_new_array();
    int rc = list ? bind_text(stmt, 1, task) : SQLITE_NOMEM;
    if (rc == SQLITE_OK)
        rc = sqlite3_step(stmt);
    while (rc == SQLITE_ROW) {
        const void *serialized = sqlite3_column_text(stmt, 0);
        json_object *file = json_parse(serialized, (size_t)sqlite3_column_bytes(stmt, 0));
        if (!file || json_object_array_add(list, file) < 0) {
            json_object_put(file);
            rc = SQLITE_ERROR;
            break;
        }
        rc = sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        json_object_put(list);
        return -1;
    }
    *descriptors = list;
    return 0;
}

int store_task_pending(Store *store, const char *task, int unknown, double recheck, unsigned checks)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "UPDATE tasks SET status=?,recheck_at=?,checks=? WHERE id=?") < 0)
        return -1;
    return done(stmt, bind_text(stmt, 1, unknown ? "unknown" : "queued") | sqlite3_bind_double(stmt, 2, recheck) |
              sqlite3_bind_int64(stmt, 3, checks) | bind_text(stmt, 4, task));
}

int store_task_begin(Store *store, const char *task, int64_t attempt_ms, double recheck)
{
    if (execute(store, "BEGIN IMMEDIATE") < 0)
        return -1;
    int result = store_task_pending(store, task, 1, recheck, 0);
    sqlite3_stmt *stmt = NULL;
    if (result == 0)
        result = prepare(store, &stmt, "INSERT OR REPLACE INTO state(key,value) VALUES ('mail_attempt:'||?,?)");
    if (result == 0)
        result = done(stmt, bind_text(stmt, 1, task) | sqlite3_bind_int64(stmt, 2, attempt_ms));
    return finish(store, result);
}

static int update_task_finish(Store *store, const char *task, const char *gmail_id)
{
    sqlite3_stmt *stmt = NULL;
    if (!gmail_id) {
        if (prepare(store, &stmt, "UPDATE tasks SET status='failed' WHERE id=?") < 0)
            return -1;
        return done(stmt, bind_text(stmt, 1, task));
    }
    if (prepare(store, &stmt, "UPDATE tasks SET status='sent',gmail_id=?,text=NULL WHERE id=?") < 0)
        return -1;
    return done(stmt, bind_text(stmt, 1, gmail_id) | bind_text(stmt, 2, task));
}

static int finish_sent_task(Store *store, const char *task, const char *gmail_id, int64_t sent_ms)
{
    sqlite3_stmt *stmt = NULL;
    int result = update_task_finish(store, task, gmail_id);
    if (result == 0)
        result = advance_timestamp(store, "mail_sent_ms", sent_ms);
    if (result == 0) {
        result = prepare(store, &stmt,
            "INSERT OR IGNORE INTO staged_cleanup SELECT 't-'||task_id||'-'||position FROM task_files WHERE task_id=?");
        if (result == 0)
            result = done(stmt, bind_text(stmt, 1, task));
    }
    if (result == 0) {
        result = prepare(store, &stmt, "DELETE FROM task_files WHERE task_id=?");
        if (result == 0)
            result = done(stmt, bind_text(stmt, 1, task));
    }
    return result;
}

int store_task_finish_at(Store *store, const char *task, const char *gmail_id, int64_t sent_ms)
{
    if (!gmail_id)
        return update_task_finish(store, task, NULL);
    if (execute(store, "BEGIN IMMEDIATE") < 0)
        return -1;
    return finish(store, finish_sent_task(store, task, gmail_id, sent_ms));
}

int store_task_finish(Store *store, const char *task, const char *gmail_id)
{
    return store_task_finish_at(store, task, gmail_id, 0);
}

int store_task_unavailable(Store *store, const char *task, size_t position)
{
    if ((uintmax_t)position > INT64_MAX || execute(store, "BEGIN IMMEDIATE") < 0)
        return -1;
    sqlite3_stmt *stmt = NULL;
    int result = update_task_finish(store, task, NULL);
    if (result == 0) {
        result = prepare(store, &stmt,
            "INSERT OR IGNORE INTO staged_cleanup SELECT 't-'||task_id||'-'||position "
            "FROM task_files WHERE task_id=? AND position=?");
        if (result == 0)
            result = done(stmt, bind_text(stmt, 1, task) | sqlite3_bind_int64(stmt, 2, (sqlite3_int64)position));
    }
    return finish(store, result);
}

int store_smtp_unknown(Store *store, json_object **tasks)
{
    *tasks = json_object_new_array();
    sqlite3_stmt *stmt = NULL;
    int result = *tasks ? prepare(store, &stmt,
        "SELECT tasks.id,COALESCE(CAST(state.value AS INTEGER),0) FROM tasks "
        "LEFT JOIN state ON state.key='mail_attempt:'||tasks.id "
        "WHERE tasks.status='unknown' ORDER BY tasks.id") : -1;
    int status = SQLITE_DONE;
    while (result == 0 && (status = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *id = (const char *)sqlite3_column_text(stmt, 0);
        json_object *entry = id ? json_object_new_object() : NULL;
        json_object *identifier = id ? json_object_new_string(id) : NULL;
        json_object *attempt = json_object_new_int64(sqlite3_column_int64(stmt, 1));
        if (!entry || !identifier || !attempt) {
            json_object_put(identifier);
            json_object_put(attempt);
            json_object_put(entry);
            result = -1;
        } else {
            int added = json_object_object_add(entry, "id", identifier);
            if (added)
                json_object_put(identifier);
            int timestamp = json_object_object_add(entry, "attempt_ms", attempt);
            if (timestamp)
                json_object_put(attempt);
            if (added || timestamp || json_object_array_add(*tasks, entry)) {
                json_object_put(entry);
                result = -1;
            }
        }
    }
    if (status != SQLITE_DONE)
        result = -1;
    sqlite3_finalize(stmt);
    if (result < 0) {
        json_object_put(*tasks);
        *tasks = NULL;
    }
    return result;
}

int store_smtp_resolve(Store *store, const char *task, const char *sent_id)
{
    if (execute(store, "BEGIN IMMEDIATE") < 0)
        return -1;
    sqlite3_stmt *stmt = NULL;
    int result = prepare(store, &stmt,
        "SELECT COALESCE(CAST(state.value AS INTEGER),0) FROM tasks "
        "LEFT JOIN state ON state.key='mail_attempt:'||tasks.id "
        "WHERE tasks.id=? AND tasks.status='unknown'");
    int64_t attempted = 0;
    if (result == 0) {
        int status = bind_text(stmt, 1, task);
        if (status == SQLITE_OK)
            status = sqlite3_step(stmt);
        result = status == SQLITE_ROW ? 0 : status == SQLITE_DONE ? 1 : -1;
        if (status == SQLITE_ROW)
            attempted = sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
    }
    if (result == 0)
        result = sent_id ? finish_sent_task(store, task, sent_id, attempted)
                         : store_task_pending(store, task, 0, 0, 0);
    if (result > 0) {
        if (execute(store, "ROLLBACK") < 0)
            return -1;
        return 1;
    }
    return finish(store, result);
}

int store_reply_seen(Store *store, const char *gmail_id, int *seen)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "SELECT 1 FROM gmail_replies WHERE id=?") < 0)
        return -1;
    int rc = bind_text(stmt, 1, gmail_id);
    if (rc == SQLITE_OK)
        rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    *seen = rc == SQLITE_ROW;
    return rc == SQLITE_ROW || rc == SQLITE_DONE ? 0 : -1;
}

static int enqueue(sqlite3_stmt *stmt, const char *gmail_id, const uint8_t *text, size_t len,
                   const char *filename, size_t position, OutboxStage *stage)
{
    char id[45];
    if (client_id("wechat-dots-", id) < 0)
        return -1;
    int rc = sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT) | bind_text(stmt, 2, gmail_id) |
             sqlite3_bind_text(stmt, 3, (const char *)text, (int)len, SQLITE_STATIC) |
             bind_text(stmt, 4, filename);
    rc |= filename ? sqlite3_bind_int64(stmt, 5, (sqlite3_int64)position) : sqlite3_bind_null(stmt, 5);
    /* A negative due time reserves this item for the collector's local file staging. */
    rc |= sqlite3_bind_double(stmt, 6, stage ? -1 : 0);
    if (rc == SQLITE_OK)
        rc = sqlite3_step(stmt);
    sqlite3_reset(stmt);
    if (rc == SQLITE_DONE && stage)
        memcpy(stage->client_id, id, sizeof id);
    return rc == SQLITE_DONE ? 0 : -1;
}

static int enqueue_reply(Store *store, const char *gmail_id, const Reply *reply,
                         OutboxStage *stages, size_t stage_count)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt,
        "INSERT INTO outbox(client_id,gmail_id,text,filename,file_position,retry_at) VALUES (?,?,?,?,?,?)") < 0)
        return -1;
    int result = 0;
    const uint8_t *text = reply->text.data;
    size_t offset = 0;
    while (result == 0 && offset < reply->text.len) {
        size_t remaining = reply->text.len - offset;
        size_t end = offset + (remaining < 1800 ? remaining : 1800);
        if (end < reply->text.len) {
            while (end > offset && (text[end] & 0xc0) == 0x80)
                --end;
            if (end == offset) {
                result = -1;
                break;
            }
            size_t midpoint = offset + (end - offset) / 2;
            for (size_t line = end; line > midpoint; --line) {
                if (text[line - 1] == '\n') {
                    end = line;
                    break;
                }
            }
        }
        result = enqueue(stmt, gmail_id, text + offset, end - offset, NULL, 0, NULL);
        offset = end;
    }
    size_t index = 0;
    for (size_t i = 0; result == 0 && i < reply->count; i++) {
        OutboxStage *stage = NULL;
        if (index < stage_count && stages[index].position == i)
            stage = &stages[index++];
        result = enqueue(stmt, gmail_id, (const uint8_t *)"", 0, reply->files[i].name, i, stage);
    }
    sqlite3_finalize(stmt);
    if (result < 0 || index != stage_count)
        return -1;
    return reply->text.len || reply->count ? advance_timestamp(store, "mail_reply_ms", reply->received_ms) : 0;
}

static int release_mail_source(Store *store, const char *key)
{
    sqlite3_stmt *stmt = NULL;
    int result = prepare(store, &stmt,
        "INSERT OR IGNORE INTO staged_cleanup SELECT ?1 WHERE NOT EXISTS("
        "SELECT 1 FROM mail_sources AS source JOIN outbox ON outbox.gmail_id=source.source_id "
        "WHERE source.spool_key=?1)");
    if (result == 0)
        result = done(stmt, bind_text(stmt, 1, key));
    if (result == 0) {
        result = prepare(store, &stmt,
            "DELETE FROM mail_sources WHERE spool_key=?1 AND NOT EXISTS("
            "SELECT 1 FROM outbox WHERE outbox.gmail_id=mail_sources.source_id)");
        if (result == 0)
            result = done(stmt, bind_text(stmt, 1, key));
    }
    return result;
}

int store_reply_key(Store *store, const char *key, const char *source_id,
                     const char *source_key, const Reply *reply, OutboxStage *stages,
                     size_t stage_count)
{
    if (execute(store, "BEGIN IMMEDIATE") < 0)
        return -1;
    sqlite3_stmt *stmt = NULL;
    int result = prepare(store, &stmt, "INSERT OR IGNORE INTO gmail_replies VALUES (?)");
    if (result == 0)
        result = done(stmt, bind_text(stmt, 1, key));
    int received = result == 0 && sqlite3_changes(store->db);
    if (received)
        result = enqueue_reply(store, source_id, reply, stages, stage_count);
    if (result == 0 && source_key) {
        if (received) {
            result = prepare(store, &stmt,
                "INSERT INTO mail_sources(source_id,spool_key) VALUES (?,?) "
                "ON CONFLICT(source_id) DO UPDATE SET spool_key=excluded.spool_key");
            if (result == 0)
                result = done(stmt, bind_text(stmt, 1, source_id) | bind_text(stmt, 2, source_key));
        }
        if (result == 0)
            result = release_mail_source(store, source_key);
    }
    return finish(store, result);
}

int store_reply_with_stages(Store *store, const char *gmail_id, const Reply *reply,
                            OutboxStage *stages, size_t stage_count)
{
    return store_reply_key(store, gmail_id, gmail_id, NULL, reply, stages, stage_count);
}

int store_reply(Store *store, const char *gmail_id, const Reply *reply)
{
    return store_reply_with_stages(store, gmail_id, reply, NULL, 0);
}

int store_release_stages(Store *store)
{
    return execute(store, "UPDATE outbox SET retry_at=0 WHERE retry_at<0");
}

int store_context(Store *store, Context *context)
{
    char *serialized = NULL;
    if (store_get(store, "context", &serialized) < 0)
        return -1;
    if (!serialized)
        return 0;
    json_object *object = json_parse(serialized, strlen(serialized));
    free(serialized);
    if (!object)
        return -1;
    const char *token = json_string(object, "token");
    const char *source = json_string(object, "source");
    json_object *stamp = json_field(object, "created");
    double created = json_object_get_double(stamp);
    int result = -1;
    if (token && *token && source && *source && isfinite(created) &&
        (json_object_is_type(stamp, json_type_int) || json_object_is_type(stamp, json_type_double))) {
        context->token = strdup(token);
        context->source = strdup(source);
        context->created = created;
        if (!context->token || !context->source)
            context_clear(context);
        else
            result = 0;
    }
    json_object_put(object);
    return result;
}

void context_clear(Context *context)
{
    free(context->token);
    free(context->source);
    *context = (Context){0};
}

int store_next_delivery(Store *store, double now, const char *source,
                        Delivery *delivery, double *next_due)
{
    *next_due = INFINITY;
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt,
        "SELECT sequence,client_id,text,gmail_id,filename,file_position,prepared,attempts,retry_at "
        "FROM outbox pending WHERE retry_at>=0 AND rejected_context IS NOT ?2 AND NOT EXISTS ("
        "SELECT 1 FROM outbox earlier WHERE earlier.gmail_id=pending.gmail_id AND earlier.sequence<pending.sequence) "
        "ORDER BY retry_at>?1,CASE WHEN retry_at>?1 THEN retry_at ELSE 0 END,sequence LIMIT 1") < 0)
        return -1;
    int rc = sqlite3_bind_double(stmt, 1, now) | bind_text(stmt, 2, source);
    if (rc == SQLITE_OK)
        rc = sqlite3_step(stmt);
    int result = 0;
    if (rc == SQLITE_ROW) {
        *next_due = sqlite3_column_double(stmt, 8);
        if (*next_due <= now) {
            delivery->sequence = sqlite3_column_int64(stmt, 0);
            delivery->position = (size_t)sqlite3_column_int64(stmt, 5);
            delivery->attempts = (unsigned)sqlite3_column_int64(stmt, 7);
            if (read_text(stmt, 1, &delivery->client_id) < 0 ||
                read_message(stmt, 2, &delivery->text_buffer, &delivery->text) < 0 ||
                read_text(stmt, 3, &delivery->gmail_id) < 0 || read_text(stmt, 4, &delivery->filename) < 0 ||
                read_text(stmt, 6, &delivery->prepared) < 0)
                result = -1;
        }
    } else if (rc != SQLITE_DONE) {
        result = -1;
    }
    sqlite3_finalize(stmt);
    return result;
}

void delivery_clear(Delivery *delivery)
{
    free(delivery->client_id);
    bytes_clear(&delivery->text_buffer);
    free(delivery->gmail_id);
    free(delivery->filename);
    free(delivery->prepared);
    *delivery = (Delivery){0};
}

int store_save_upload(Store *store, int64_t sequence, const json_object *prepared)
{
    sqlite3_stmt *stmt = NULL;
    const char *serialized = json_object_to_json_string_ext((json_object *)prepared, JSON_C_TO_STRING_PLAIN);
    if (!serialized || prepare(store, &stmt, "UPDATE outbox SET prepared=? WHERE sequence=?") < 0)
        return -1;
    return done(stmt, bind_text(stmt, 1, serialized) | sqlite3_bind_int64(stmt, 2, sequence));
}

int store_retry_delivery(Store *store, int64_t sequence, double retry, unsigned attempts)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "UPDATE outbox SET retry_at=?,attempts=? WHERE sequence=?") < 0)
        return -1;
    return done(stmt, sqlite3_bind_double(stmt, 1, retry) | sqlite3_bind_int64(stmt, 2, attempts) |
                sqlite3_bind_int64(stmt, 3, sequence));
}

int store_reject_context(Store *store, int64_t sequence, const char *source)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "UPDATE outbox SET rejected_context=? WHERE sequence=?") < 0)
        return -1;
    return done(stmt, bind_text(stmt, 1, source) | sqlite3_bind_int64(stmt, 2, sequence));
}

static int remove_delivery(Store *store, int64_t sequence)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "DELETE FROM outbox WHERE sequence=?") < 0)
        return -1;
    return done(stmt, sqlite3_bind_int64(stmt, 1, sequence));
}

int store_attachment_done(Store *store, int64_t sequence)
{
    if (execute(store, "BEGIN IMMEDIATE") < 0)
        return -1;
    sqlite3_stmt *stmt = NULL;
    char *source_key = NULL;
    int result = prepare(store, &stmt,
        "SELECT mail_sources.spool_key FROM outbox JOIN mail_sources "
        "ON outbox.gmail_id=mail_sources.source_id WHERE outbox.sequence=?");
    if (result == 0) {
        int status = sqlite3_bind_int64(stmt, 1, sequence);
        if (status == SQLITE_OK)
            status = sqlite3_step(stmt);
        result = status == SQLITE_ROW ? read_text(stmt, 0, &source_key) : status == SQLITE_DONE ? 0 : -1;
        sqlite3_finalize(stmt);
    }
    if (result == 0)
        result = prepare(store, &stmt,
        "INSERT OR IGNORE INTO staged_cleanup SELECT 'r-'||client_id FROM outbox WHERE sequence=? AND filename IS NOT NULL");
    if (result == 0)
        result = done(stmt, sqlite3_bind_int64(stmt, 1, sequence));
    if (result == 0)
        result = remove_delivery(store, sequence);
    if (result == 0 && source_key)
        result = release_mail_source(store, source_key);
    free(source_key);
    return finish(store, result);
}

int store_delivery_done(Store *store, int64_t sequence)
{
    return store_attachment_done(store, sequence);
}

int store_cleanup_next(Store *store, char **key)
{
    *key = NULL;
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "SELECT key FROM staged_cleanup LIMIT 1") < 0)
        return -1;
    int rc = sqlite3_step(stmt);
    int result = rc == SQLITE_ROW ? read_text(stmt, 0, key) : rc == SQLITE_DONE ? 0 : -1;
    sqlite3_finalize(stmt);
    return result;
}

int store_cleanup_done(Store *store, const char *key)
{
    sqlite3_stmt *stmt = NULL;
    if (prepare(store, &stmt, "DELETE FROM staged_cleanup WHERE key=?") < 0)
        return -1;
    return done(stmt, bind_text(stmt, 1, key));
}
