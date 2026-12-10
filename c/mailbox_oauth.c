#include "mailbox_oauth.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct MailboxOAuth {
    HttpClient http;
    char *url, *client, *secret, *scope, *filename, *journal, *lockfile, *ca;
    char *token, *rejected;
    int64_t deadline;
    char identity[65];
    json_object *pending;
};

static int oauth_error(BridgeError *error, const char *reason)
{
    return bridge_error(error, "邮箱 OAuth", 0, BRIDGE_NOT_SUBMITTED, reason);
}

static const char *config_string(json_object *object, const char *name)
{
    json_object *value = json_field(object, name);
    const char *text = json_string(object, name);
    if (!text || !*text || strlen(text) != (size_t)json_object_get_string_len(value))
        return NULL;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p < 32 || *p == 127)
            return NULL;
    }
    return text;
}

static char *suffix_path(const char *path, const char *suffix)
{
    Bytes bytes = {0};
    if (bytes_append(&bytes, path, strlen(path)) || bytes_append(&bytes, suffix, strlen(suffix))) {
        bytes_clear(&bytes);
        return NULL;
    }
    return (char *)bytes.data;
}

static int https_endpoint(const char *url)
{
    CURLU *parsed = curl_url();
    char *scheme = NULL, *host = NULL, *user = NULL, *fragment = NULL;
    int valid = parsed && curl_url_set(parsed, CURLUPART_URL, url, 0) == CURLUE_OK &&
                curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
                !strcasecmp(scheme, "https") &&
                curl_url_get(parsed, CURLUPART_HOST, &host, 0) == CURLUE_OK && *host &&
                curl_url_get(parsed, CURLUPART_USER, &user, 0) == CURLUE_NO_USER &&
                curl_url_get(parsed, CURLUPART_FRAGMENT, &fragment, 0) == CURLUE_NO_FRAGMENT;
    curl_free(scheme);
    curl_free(host);
    curl_free(user);
    curl_free(fragment);
    curl_url_cleanup(parsed);
    return valid;
}

static int set_value(json_object *object, const char *name, json_object *value)
{
    if (value && json_object_object_add(object, name, value) == 0)
        return 0;
    json_object_put(value);
    return -1;
}

static int check_identity(const MailboxOAuth *oauth, json_object *tokens, BridgeError *error)
{
    json_object *value = json_field(tokens, "bridge_oauth_identity");
    const char *identity = config_string(tokens, "bridge_oauth_identity");
    if (!value)
        return json_field(tokens, "access_token") ?
               oauth_error(error, "OAuth access token cache is missing its endpoint and client identity") : 0;
    return identity && !strcmp(identity, oauth->identity) ? 0 :
           oauth_error(error, "OAuth token identity does not match the configured endpoint and client");
}

static int64_t token_generation(json_object *tokens)
{
    json_object *value = json_field(tokens, "bridge_oauth_generation");
    if (!value)
        return 0;
    return json_object_is_type(value, json_type_int) ? json_object_get_int64(value) : -1;
}

static int initial_authorization(json_object *tokens)
{
    return config_string(tokens, "refresh_token") && !json_field(tokens, "access_token") &&
           !json_field(tokens, "bridge_oauth_identity") && token_generation(tokens) == 0;
}

static int authorization_state(json_object *tokens, char output[65])
{
    const char *refresh = config_string(tokens, "refresh_token");
    const char *identity = config_string(tokens, "bridge_oauth_identity");
    int64_t generation = token_generation(tokens);
    if (!refresh || generation < 0)
        return -1;
    char number[32];
    int length = snprintf(number, sizeof number, "%" PRId64, generation);
    uint8_t digest[32];
    unsigned size = 0;
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    int valid = length > 0 && (size_t)length < sizeof number && context &&
                EVP_DigestInit_ex(context, EVP_sha256(), NULL) == 1 &&
                EVP_DigestUpdate(context, refresh, strlen(refresh) + 1) == 1 &&
                EVP_DigestUpdate(context, identity ? identity : "", identity ? strlen(identity) + 1 : 1) == 1 &&
                EVP_DigestUpdate(context, number, (size_t)length) == 1 &&
                EVP_DigestFinal_ex(context, digest, &size) == 1 && size == sizeof digest;
    EVP_MD_CTX_free(context);
    if (!valid)
        return -1;
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof digest; i++) {
        output[2 * i] = digits[digest[i] >> 4];
        output[2 * i + 1] = digits[digest[i] & 15];
    }
    output[64] = 0;
    return 0;
}

static int same_authorization(json_object *pending, json_object *current)
{
    const char *parent = config_string(pending, "bridge_oauth_parent");
    char actual[65];
    if (!parent || strlen(parent) != 64 || strspn(parent, "0123456789abcdef") != 64 ||
        authorization_state(current, actual) < 0)
        return -1;
    return !strcmp(parent, actual);
}

MailboxOAuth *mailbox_oauth_open(json_object *config, const char *credential_identity,
                                  BridgeError *error)
{
    const char *url = config_string(config, "token_url");
    const char *client = config_string(config, "client_id");
    const char *filename = config_string(config, "token_file");
    const char *secret = config_string(config, "client_secret");
    const char *scope = config_string(config, "scope");
    const char *ca = config_string(config, "ca_file");
    if (!url || !client || !filename || !https_endpoint(url) || !credential_identity ||
        strlen(credential_identity) != 64 || strspn(credential_identity, "0123456789abcdef") != 64 ||
        (json_field(config, "client_secret") && !secret) ||
        (json_field(config, "scope") && !scope) || (json_field(config, "ca_file") && !ca)) {
        oauth_error(error, "invalid OAuth configuration");
        return NULL;
    }
    MailboxOAuth *oauth = calloc(1, sizeof *oauth);
    if (!oauth)
        goto allocation;
    oauth->url = strdup(url);
    oauth->client = strdup(client);
    oauth->secret = secret ? strdup(secret) : NULL;
    oauth->scope = scope ? strdup(scope) : NULL;
    oauth->filename = strdup(filename);
    oauth->journal = suffix_path(filename, ".pending");
    oauth->lockfile = suffix_path(filename, ".lock");
    oauth->ca = ca ? strdup(ca) : NULL;
    oauth->http.ca_file = oauth->ca;
    Bytes identity = {0};
    uint8_t digest[32];
    unsigned length = 0;
    int status = bytes_append(&identity, url, strlen(url) + 1) ||
                 bytes_append(&identity, client, strlen(client) + 1) ||
                 bytes_append(&identity, scope ? scope : "", scope ? strlen(scope) + 1 : 1) ||
                 bytes_append(&identity, credential_identity, 64);
    if (!status)
        status = EVP_Digest(identity.data, identity.len, digest, &length, EVP_sha256(), NULL) != 1 || length != 32;
    bytes_clear(&identity);
    if (!status) {
        static const char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof digest; i++) {
            oauth->identity[2 * i] = digits[digest[i] >> 4];
            oauth->identity[2 * i + 1] = digits[digest[i] & 15];
        }
    }
    if (!status && oauth->url && oauth->client && oauth->filename && oauth->journal && oauth->lockfile &&
        (!secret || oauth->secret) && (!scope || oauth->scope) && (!ca || oauth->ca))
        return oauth;
    mailbox_oauth_close(oauth);
allocation:
    oauth_error(error, "cannot allocate OAuth state");
    return NULL;
}

void mailbox_oauth_close(MailboxOAuth *oauth)
{
    if (!oauth)
        return;
    http_close(&oauth->http);
    free(oauth->url);
    free(oauth->client);
    free(oauth->secret);
    free(oauth->scope);
    free(oauth->filename);
    free(oauth->journal);
    free(oauth->lockfile);
    free(oauth->ca);
    free(oauth->token);
    free(oauth->rejected);
    json_object_put(oauth->pending);
    free(oauth);
}

void mailbox_oauth_use_tls_cache(MailboxOAuth *oauth, CURLSH *cache)
{
    if (oauth)
        oauth->http.share = cache;
}

const char *mailbox_oauth_token(const MailboxOAuth *oauth)
{
    return oauth ? oauth->token : NULL;
}

int64_t mailbox_oauth_refresh_at(const MailboxOAuth *oauth)
{
    return oauth ? oauth->deadline : INT64_MAX;
}

double mailbox_oauth_retry_at(const MailboxOAuth *oauth)
{
    return oauth ? oauth->http.retry_at : 0;
}

void mailbox_oauth_invalidate(MailboxOAuth *oauth)
{
    if (oauth) {
        if (oauth->token) {
            free(oauth->rejected);
            oauth->rejected = oauth->token;
            oauth->token = NULL;
        }
        oauth->deadline = 0;
    }
}

static int private_file(int fd)
{
    struct stat status;
    return fd >= 0 && fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
           status.st_uid == geteuid() && !(status.st_mode & 0077);
}

static int read_tokens(const char *path, int optional, json_object **result, BridgeError *error)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && optional && errno == ENOENT)
        return 0;
    if (!private_file(fd)) {
        if (fd >= 0)
            close(fd);
        return oauth_error(error, "cannot safely open private OAuth tokens");
    }
    uint8_t block[4096];
    Bytes bytes = {0};
    int status = 0;
    for (;;) {
        ssize_t count = read(fd, block, sizeof block);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 || (count && bytes_append(&bytes, block, (size_t)count) < 0)) {
            status = -1;
            break;
        }
        if (!count)
            break;
    }
    close(fd);
    if (status == 0)
        status = json_decode(bytes.data, bytes.len, result);
    bytes_clear(&bytes);
    if (status < 0 || !json_object_is_type(*result, json_type_object)) {
        json_object_put(*result);
        *result = NULL;
        return oauth_error(error, "cannot read OAuth token object");
    }
    return 0;
}

static int sync_directory(const char *path)
{
    char *directory = strdup(path);
    if (!directory)
        return -1;
    char *slash = strrchr(directory, '/');
    if (slash)
        slash[slash == directory ? 1 : 0] = 0;
    else
        memcpy(directory, ".", 2);
    int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    free(directory);
    if (fd < 0)
        return -1;
    int status = fsync(fd);
    close(fd);
    return status;
}

static int save_journal(MailboxOAuth *oauth, BridgeError *error)
{
    const char *data = json_object_to_json_string_ext(oauth->pending, JSON_C_TO_STRING_PLAIN);
    char *temporary = suffix_path(oauth->filename, ".tmp-XXXXXX");
    int fd = temporary ? mkstemp(temporary) : -1;
    int result = data && fd >= 0 && fchmod(fd, 0600) == 0 ? 0 : -1;
    size_t offset = 0, length = data ? strlen(data) : 0;
    while (result == 0 && offset < length) {
        ssize_t written = write(fd, data + offset, length - offset);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            result = -1;
        else
            offset += (size_t)written;
    }
    if (result == 0)
        result = fdatasync(fd);
    if (fd >= 0 && close(fd) < 0)
        result = -1;
    if (result == 0)
        result = link(temporary, oauth->journal);
    if (temporary)
        unlink(temporary);
    free(temporary);
    if (result == 0)
        result = sync_directory(oauth->filename);
    return result == 0 ? 0 : oauth_error(error, "cannot persist refreshed OAuth tokens");
}

static int restore_journal(MailboxOAuth *oauth, BridgeError *error)
{
    json_object *current = NULL;
    if (read_tokens(oauth->filename, 1, &current, error) < 0)
        return -1;
    if (current && check_identity(oauth, current, error) < 0) {
        json_object_put(current);
        return -1;
    }
    json_object *journal = NULL;
    if (read_tokens(oauth->journal, 1, &journal, error) < 0) {
        json_object_put(current);
        return -1;
    }
    if (!journal) {
        json_object_put(current);
        return 0;
    }
    const char *identity = config_string(journal, "bridge_oauth_identity");
    const char *parent = config_string(journal, "bridge_oauth_parent");
    int matching_identity = identity && !strcmp(identity, oauth->identity);
    int result = matching_identity && token_generation(journal) > 0 && parent && strlen(parent) == 64 &&
                 strspn(parent, "0123456789abcdef") == 64 &&
                 config_string(journal, "access_token") && config_string(journal, "refresh_token") ? 0 : -1;
    int related = current && matching_identity && result == 0 ? same_authorization(journal, current) : 0;
    if (current && matching_identity && result == 0 && related < 0)
        result = oauth_error(error, "cannot verify the OAuth recovery authorization");
    int other_identity = identity && strlen(identity) == 64 &&
                         strspn(identity, "0123456789abcdef") == 64 && !matching_identity;
    int superseded = current && (other_identity ||
                     (result == 0 && initial_authorization(current) && related == 0));
    if (superseded)
        result = unlink(oauth->journal);
    if (result == 0) {
        if (matching_identity && !superseded)
            result = current && (related == 0 ||
                                 token_generation(current) >= token_generation(journal))
                     ? unlink(oauth->journal) : rename(oauth->journal, oauth->filename);
    }
    if (result == 0)
        result = sync_directory(oauth->filename);
    json_object_put(journal);
    json_object_put(current);
    return result == 0 ? 0 : oauth_error(error, "cannot restore refreshed OAuth tokens");
}

static int persist_pending(MailboxOAuth *oauth, BridgeError *error)
{
    json_object *current = NULL;
    int result = read_tokens(oauth->filename, 1, &current, error);
    if (result == 0 && current)
        result = check_identity(oauth, current, error);
    int related = result == 0 && current ? same_authorization(oauth->pending, current) : 1;
    if (result == 0 && related < 0)
        result = oauth_error(error, "cannot verify the pending OAuth authorization");
    int superseded = result == 0 && related == 0;
    json_object_put(current);
    if (result == 0 && !superseded) {
        result = save_journal(oauth, error);
        if (result == 0)
            result = restore_journal(oauth, error);
    }
    if (result == 0) {
        json_object_put(oauth->pending);
        oauth->pending = NULL;
    }
    return result;
}

static int append_form(Bytes *form, const char *name, const char *value)
{
    if (!value)
        return 0;
    char *escaped = http_escape(value);
    int result = !escaped || (form->len && bytes_append(form, "&", 1)) ||
                 bytes_append(form, name, strlen(name)) || bytes_append(form, "=", 1) ||
                 bytes_append(form, escaped, escaped ? strlen(escaped) : 0);
    free(escaped);
    return result ? -1 : 0;
}

static int cache_token(MailboxOAuth *oauth, json_object *tokens, int64_t wall_now,
                         int64_t monotonic_now, BridgeError *error)
{
    const char *access = config_string(tokens, "access_token");
    json_object *expiry = json_field(tokens, "expires_at");
    if (!access || !json_object_is_type(expiry, json_type_int))
        return 1;
    int64_t expires = json_object_get_int64(expiry);
    if (expires <= wall_now || (oauth->rejected && !strcmp(access, oauth->rejected)))
        return 1;
    json_object *refresh = json_field(tokens, "refresh_at");
    int64_t ready = json_object_is_type(refresh, json_type_int) ? json_object_get_int64(refresh) :
                    expires - (expires - wall_now > 45 ? 45 : 0);
    if (ready <= wall_now || ready > expires)
        return 1;
    int64_t remaining = ready - wall_now;
    char *copy = strdup(access);
    if (!copy)
        return oauth_error(error, "cannot retain OAuth access token");
    free(oauth->token);
    oauth->token = copy;
    oauth->deadline = remaining > INT64_MAX - monotonic_now ? INT64_MAX : monotonic_now + remaining;
    free(oauth->rejected);
    oauth->rejected = NULL;
    return 0;
}

static int refresh_tokens(MailboxOAuth *oauth, json_object *tokens, int64_t wall_now,
                            BridgeError *error)
{
    const char *refresh = config_string(tokens, "refresh_token");
    if (!refresh)
        return oauth_error(error, "missing OAuth refresh token");
    char parent[65];
    if (authorization_state(tokens, parent) < 0)
        return oauth_error(error, "cannot identify OAuth authorization state");
    Bytes form = {0};
    json_object *response = NULL;
    int result = append_form(&form, "grant_type", "refresh_token") ||
                 append_form(&form, "client_id", oauth->client) ||
                 append_form(&form, "client_secret", oauth->secret) ||
                 append_form(&form, "scope", oauth->scope) || append_form(&form, "refresh_token", refresh);
    if (result)
        result = oauth_error(error, "cannot build OAuth refresh request");
    else
        result = google_request_json(&oauth->http, "邮箱 OAuth", "POST", oauth->url, NULL,
                    "Content-Type: application/x-www-form-urlencoded", &form, 20000,
                    GOOGLE_ONCE, &response, error);
    bytes_clear(&form);
    if (result < 0)
        goto done;
    const char *access = config_string(response, "access_token");
    const char *rotated = config_string(response, "refresh_token");
    const char *type = config_string(response, "token_type");
    json_object *lifetime = json_field(response, "expires_in");
    int64_t seconds = lifetime && json_object_is_type(lifetime, json_type_int)
                      ? json_object_get_int64(lifetime) : lifetime ? 0 : INT64_MAX - wall_now;
    int64_t generation = token_generation(tokens);
    if (!access || seconds <= 0 || seconds > INT64_MAX - wall_now ||
        generation < 0 || generation == INT64_MAX ||
        (json_field(response, "refresh_token") && !rotated) ||
        (json_field(response, "token_type") && (!type || strcasecmp(type, "Bearer")))) {
        result = oauth_error(error, "invalid OAuth refresh response");
        goto done;
    }
    if (set_value(tokens, "access_token", json_object_new_string(access)) ||
        (rotated && set_value(tokens, "refresh_token", json_object_new_string(rotated))) ||
        set_value(tokens, "expires_at", json_object_new_int64(wall_now + seconds)) ||
        set_value(tokens, "refresh_at", json_object_new_int64(wall_now + seconds -
                      (lifetime ? (seconds > 90 ? 45 : seconds / 2) : 0))) ||
        set_value(tokens, "bridge_oauth_generation", json_object_new_int64(generation + 1)) ||
        set_value(tokens, "bridge_oauth_parent", json_object_new_string(parent)) ||
        set_value(tokens, "bridge_oauth_identity", json_object_new_string(oauth->identity))) {
        result = oauth_error(error, "cannot retain refreshed OAuth credentials");
        goto done;
    }
    oauth->pending = json_object_get(tokens);
done:
    json_object_put(response);
    return result;
}

int mailbox_oauth_ensure(MailboxOAuth *oauth, BridgeError *error)
{
    struct timespec stamp;
    if (!oauth || clock_gettime(CLOCK_MONOTONIC, &stamp) < 0)
        return oauth_error(error, "cannot read OAuth token clock");
    if (oauth->token && stamp.tv_sec < oauth->deadline && !oauth->pending)
        return 0;
    int fd = open(oauth->lockfile, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (!private_file(fd) || flock(fd, LOCK_EX) < 0) {
        if (fd >= 0)
            close(fd);
        return oauth_error(error, "cannot lock OAuth token state");
    }
    json_object *tokens = NULL;
    int result = restore_journal(oauth, error);
    if (result == 0 && oauth->pending)
        result = persist_pending(oauth, error);
    if (result == 0)
        result = read_tokens(oauth->filename, 0, &tokens, error);
    if (result == 0)
        result = check_identity(oauth, tokens, error);
    if (result == 0 && token_generation(tokens) < 0)
        result = oauth_error(error, "invalid OAuth token generation");
    int64_t wall_now = (int64_t)time(NULL);
    if (result == 0 && (wall_now < 0 || clock_gettime(CLOCK_MONOTONIC, &stamp) < 0))
        result = oauth_error(error, "cannot read OAuth token clock");
    if (result == 0)
        result = cache_token(oauth, tokens, wall_now, stamp.tv_sec, error);
    if (result > 0) {
        result = refresh_tokens(oauth, tokens, wall_now, error);
        if (result == 0)
            result = persist_pending(oauth, error);
        if (result == 0) {
            json_object_put(tokens);
            tokens = NULL;
            result = read_tokens(oauth->filename, 0, &tokens, error);
            if (result == 0)
                result = check_identity(oauth, tokens, error);
            if (result == 0)
                result = cache_token(oauth, tokens, wall_now, stamp.tv_sec, error);
            if (result > 0)
                result = oauth_error(error, "OAuth authorization changed or expired during refresh; retry required");
        }
    }
    json_object_put(tokens);
    close(fd);
    return result;
}
