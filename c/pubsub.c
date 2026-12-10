#include "bridge.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static const char token_url[] = "https://oauth2.googleapis.com/token";
static const char scope[] = "https://www.googleapis.com/auth/pubsub";

struct PubSub {
    HttpClient http;
    EVP_PKEY *key;
    char *issuer;
    char *account;
    char *topic;
    char *pull_url;
    char *ack_url;
    char *token;
    int64_t token_deadline;
};

static char *resource_name(const char *prefix, const char *value, const char *suffix)
{
    Bytes name = {0};
    if (bytes_append(&name, prefix, strlen(prefix)) || bytes_append(&name, value, strlen(value)) ||
        bytes_append(&name, suffix, strlen(suffix))) {
        bytes_clear(&name);
        return NULL;
    }
    return (char *)name.data;
}

PubSub *pubsub_open(json_object *config, const char *account, CURLSH *cache, BridgeError *error)
{
    const char *project = json_string(config, "project_id");
    const char *issuer = json_string(config, "client_email");
    const char *pem = json_string(config, "private_key");
    if (!project || !*project || !issuer || !*issuer || !pem)
        goto invalid;
    PubSub *sub = calloc(1, sizeof *sub);
    if (!sub)
        goto invalid;
    sub->http.share = cache;
    BIO *reader = BIO_new_mem_buf(pem, -1);
    sub->key = reader ? PEM_read_bio_PrivateKey(reader, NULL, NULL, (void *)"") : NULL;
    BIO_free(reader);
    sub->issuer = strdup(issuer);
    sub->account = strdup(account);
    char *escaped = http_escape(project);
    const char endpoint[] = "https://pubsub.googleapis.com/v1/projects/";
    if (escaped) {
        sub->pull_url = resource_name(endpoint, escaped, "/subscriptions/wechat-dots-gmail-bridge:pull");
        sub->ack_url = resource_name(endpoint, escaped, "/subscriptions/wechat-dots-gmail-bridge:acknowledge");
    }
    sub->topic = resource_name("projects/", project, "/topics/wechat-dots-gmail");
    free(escaped);
    if (sub->key && EVP_PKEY_base_id(sub->key) == EVP_PKEY_RSA && sub->issuer && sub->account &&
        sub->pull_url && sub->ack_url && sub->topic)
        return sub;
    pubsub_close(sub);
invalid:
    bridge_error(error, "Google Pub/Sub", 0, 0, "cannot load service account key");
    return NULL;
}

void pubsub_close(PubSub *sub)
{
    if (!sub)
        return;
    http_close(&sub->http);
    EVP_PKEY_free(sub->key);
    free(sub->issuer);
    free(sub->account);
    free(sub->topic);
    free(sub->pull_url);
    free(sub->ack_url);
    free(sub->token);
    free(sub);
}

const char *pubsub_topic(const PubSub *sub)
{
    return sub->topic;
}

double pubsub_retry_at(const PubSub *sub)
{
    return sub->http.retry_at;
}

static int add_claim(json_object *object, const char *name, json_object *value)
{
    if (value && json_object_object_add(object, name, value) == 0)
        return 0;
    json_object_put(value);
    return -1;
}

static int append_segment(Bytes *jwt, const void *data, size_t length)
{
    Bytes encoded = {0};
    int rc = bytes_base64_encode(data, length, 1, 0, &encoded) ||
             (jwt->len && bytes_append(jwt, ".", 1)) || bytes_append(jwt, encoded.data, encoded.len);
    bytes_clear(&encoded);
    return rc ? -1 : 0;
}

static int sign_assertion(const PubSub *sub, Bytes *jwt)
{
    static const char header[] = "{\"alg\":\"RS256\",\"typ\":\"JWT\"}";
    int64_t now = (int64_t)time(NULL);
    json_object *claims = json_object_new_object();
    EVP_MD_CTX *signer = EVP_MD_CTX_new();
    int rc = -1;
    unsigned char *signature = NULL;
    size_t size = 0;
    if (now < 0 || now > INT64_MAX - 3600 || !claims || !signer ||
        add_claim(claims, "iss", json_object_new_string(sub->issuer)) ||
        add_claim(claims, "scope", json_object_new_string(scope)) ||
        add_claim(claims, "aud", json_object_new_string(token_url)) ||
        add_claim(claims, "iat", json_object_new_int64(now)) ||
        add_claim(claims, "exp", json_object_new_int64(now + 3600)))
        goto done;
    const char *payload = json_object_to_json_string_ext(claims, JSON_C_TO_STRING_PLAIN);
    if (payload && append_segment(jwt, header, sizeof header - 1) == 0 &&
        append_segment(jwt, payload, strlen(payload)) == 0 &&
        EVP_DigestSignInit(signer, NULL, EVP_sha256(), NULL, sub->key) == 1 &&
        EVP_DigestSignUpdate(signer, jwt->data, jwt->len) == 1 &&
        EVP_DigestSignFinal(signer, NULL, &size) == 1 && size &&
        (signature = malloc(size)) && EVP_DigestSignFinal(signer, signature, &size) == 1)
        rc = append_segment(jwt, signature, size);
done:
    free(signature);
    EVP_MD_CTX_free(signer);
    json_object_put(claims);
    return rc;
}

static int ensure_token(PubSub *sub, BridgeError *error)
{
    struct timespec stamp;
    if (clock_gettime(CLOCK_MONOTONIC, &stamp))
        return bridge_error(error, "Pub/Sub OAuth", 0, 0, "cannot read token clock");
    if (sub->token && stamp.tv_sec < sub->token_deadline)
        return 0;
    static const char grant[] = "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=";
    Bytes jwt = {0}, body = {0};
    json_object *response = NULL;
    int rc;
    if (sign_assertion(sub, &jwt) || bytes_append(&body, grant, sizeof grant - 1) ||
        bytes_append(&body, jwt.data, jwt.len))
        rc = bridge_error(error, "Pub/Sub OAuth", 0, 0, "cannot sign token request");
    else if ((rc = google_request_json(&sub->http, "Pub/Sub OAuth", "POST", token_url, NULL,
                 "Content-Type: application/x-www-form-urlencoded", &body, 20000, 0, &response, error)) == 0)
        rc = google_save_token(response, stamp.tv_sec, &sub->token, &sub->token_deadline, error);
    json_object_put(response);
    bytes_clear(&body);
    bytes_clear(&jwt);
    return rc;
}

static int post(PubSub *sub, const char *url, const char *json, long timeout_ms,
                json_object **response, BridgeError *error)
{
    if (!json)
        return bridge_error(error, "Google Pub/Sub", 0, 0, "cannot encode request");
    if (ensure_token(sub, error))
        return -1;
    Bytes body = {.data = (uint8_t *)json, .len = strlen(json)};
    int rc = google_request_json(&sub->http, "Google Pub/Sub", "POST", url, sub->token,
                                 "Content-Type: application/json", &body, timeout_ms, 0, response, error);
    if (rc && error && error->http_status == 401)
        sub->token_deadline = 0;
    return rc;
}

/* A foreign or malformed notice contributes no history. Local failures require redelivery. */
static int notice_history(const PubSub *sub, json_object *notice, uint64_t *history)
{
    *history = 0;
    json_object *data = json_field(json_field(notice, "message"), "data");
    if (!json_object_is_type(data, json_type_string))
        return 0;
    uint8_t local[256];
    Bytes decoded = {0};
    bytes_use_fixed(&decoded, local, sizeof local);
    json_object *payload = NULL;
    int rc = bytes_base64_decode(json_object_get_string(data), (size_t)json_object_get_string_len(data),
                                 &decoded);
    if (!rc)
        rc = json_decode(decoded.data, decoded.len, &payload);
    bytes_clear(&decoded);
    if (rc)
        return rc == DECODE_NO_MEMORY ? -1 : 0;
    json_object *account = json_field(payload, "emailAddress");
    json_object *id = json_field(payload, "historyId");
    if (json_object_is_type(account, json_type_string) &&
        (size_t)json_object_get_string_len(account) == strlen(sub->account) &&
        !strcasecmp(json_object_get_string(account), sub->account)) {
        if (json_object_is_type(id, json_type_int))
            *history = json_object_get_uint64(id);
        else if (json_object_is_type(id, json_type_string) &&
                 (size_t)json_object_get_string_len(id) == strlen(json_object_get_string(id)))
            *history = gmail_history_id(json_object_get_string(id));
    }
    json_object_put(payload);
    return *history != 0;
}

int pubsub_pull(PubSub *sub, json_object **ack, uint64_t *history, BridgeError *error)
{
    *ack = NULL;
    *history = 0;
    json_object *response = NULL, *ids = NULL;
    uint64_t highest = 0;
    int rc = post(sub, sub->pull_url, "{\"maxMessages\":16}", 120000, &response, error);
    if (rc < 0)
        return rc;
    json_object *messages = json_field(response, "receivedMessages");
    if (!messages)
        goto done;
    if (!json_object_is_type(messages, json_type_array))
        goto invalid;
    size_t count = json_object_array_length(messages);
    if (!count)
        goto done;
    ids = json_object_new_array();
    if (!ids)
        goto no_memory;
    for (size_t i = 0; i < count; i++) {
        json_object *notice = json_object_array_get_idx(messages, i);
        json_object *id = json_field(notice, "ackId");
        if (!json_object_is_type(id, json_type_string) || !json_object_get_string_len(id))
            goto invalid;
        uint64_t value;
        int match = notice_history(sub, notice, &value);
        if (match < 0)
            goto no_memory;
        if (match && value > highest)
            highest = value;
        json_object_get(id);
        if (json_object_array_add(ids, id)) {
            json_object_put(id);
            goto no_memory;
        }
    }
    *ack = json_object_new_object();
    if (!*ack || json_object_object_add(*ack, "ackIds", ids))
        goto no_memory;
    ids = NULL;
    *history = highest;
    goto done;
invalid:
    rc = bridge_error(error, "Google Pub/Sub", 0, 0, "invalid notification batch");
    goto done;
no_memory:
    json_object_put(*ack);
    *ack = NULL;
    rc = bridge_error(error, "Google Pub/Sub", 0, 0, "cannot allocate notification batch");
done:
    json_object_put(ids);
    json_object_put(response);
    return rc;
}

int pubsub_ack(PubSub *sub, json_object *ack, BridgeError *error)
{
    json_object *response = NULL;
    int rc = post(sub, sub->ack_url, json_object_to_json_string_ext(ack, JSON_C_TO_STRING_PLAIN),
                  20000, &response, error);
    json_object_put(response);
    return rc;
}
