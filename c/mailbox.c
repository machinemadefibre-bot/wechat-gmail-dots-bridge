#include "mailbox.h"
#include "mailbox_oauth.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <iconv.h>
#include <libetpan/libetpan.h>
#include <limits.h>
#include <openssl/evp.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* Declarations from libEtPan src/low-level/imap/mailimap_parser.h.
   https://github.com/dinhvh/libetpan/blob/1.9.4/src/low-level/imap/mailimap_parser.h
   The Linux libetpan.so.20 exports these functions, while some development
   packages omit that header. Reuse the library's parser for IDLE literals. */
int mailimap_response_data_parse(mailstream *stream, MMAPString *buffer,
                                 struct mailimap_parser_context *context, size_t *index,
                                 struct mailimap_response_data **result,
                                 size_t progress_rate, progress_function *progress);
int mailimap_continue_req_parse(mailstream *stream, MMAPString *buffer,
                                struct mailimap_parser_context *context, size_t *index,
                                struct mailimap_continue_req **result,
                                size_t progress_rate, progress_function *progress);

typedef struct {
    char *host;
    char *username;
    char *password;
    unsigned port;
    int implicit;
} MailEndpoint;

struct Mailbox {
    char *account;
    char *dotmail;
    char *folder;
    char *sent_folder;
    char *authserv;
    char *ca_file;
    char identity[65];
    MailEndpoint incoming, outgoing;
    MailboxOAuth *oauth;
    SpoolPool *pool;
    CURL *smtp;
    CURLM *smtp_multi;
    CURLSH *cache;
    mailimap *imap;
    mailstream *cancel_stream;
    char *selected;
    pthread_mutex_t interrupt_mutex;
    int wake[2];
    int idle_announced;
    int64_t sent_ms;
    MailboxSubmit submit;
    void *submit_context;
    MailboxRunning running;
    void *running_context;
    MailboxRunning warm_running;
    void *warm_context;
    MailboxNotice notice;
    void *notice_context;
    int64_t warm_at;
    unsigned warm_delay;
    int warming;
    Spool *accepted_source;
    char accepted_id[111];
};

static int fail(BridgeError *error, const char *reason)
{
    return bridge_error(error, "IMAP/SMTP", 0, 0, reason);
}

static const char *string_value(json_object *object, const char *key)
{
    json_object *value = json_field(object, key);
    if (!json_object_is_type(value, json_type_string))
        return NULL;
    const char *text = json_object_get_string(value);
    return text && strlen(text) == (size_t)json_object_get_string_len(value) ? text : NULL;
}

static int clean(const char *value)
{
    return value && *value && !strpbrk(value, "\r\n");
}

static int configured_address(const char *value)
{
    const char *at = value ? strchr(value, '@') : NULL;
    return clean(value) && at && at != value && at[1] && !strchr(at + 1, '@') &&
           !strpbrk(value, "<>(),;:\"\\ \t");
}

static double monotonic(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return 0;
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static int still_running(const Mailbox *mailbox)
{
    return !mailbox->running || mailbox->running(mailbox->running_context);
}

static void endpoint_clear(MailEndpoint *endpoint)
{
    free(endpoint->host);
    free(endpoint->username);
    if (endpoint->password)
        OPENSSL_cleanse(endpoint->password, strlen(endpoint->password));
    free(endpoint->password);
}

static int endpoint_open(MailEndpoint *endpoint, json_object *config,
                          const char *account, int smtp, int oauth, BridgeError *error)
{
    const char *host = string_value(config, "host");
    const char *tls = string_value(config, "tls");
    const char *username = string_value(config, "username");
    const char *password = string_value(config, "password");
    if (!clean(host) || strpbrk(host, "/\\?#@ \t") || !tls ||
        (strcmp(tls, "implicit") && strcmp(tls, "starttls")) ||
        (!oauth && !clean(password)) || (username && !clean(username)))
        return fail(error, "invalid mail endpoint configuration");
    endpoint->implicit = !strcmp(tls, "implicit");
    json_object *port = json_field(config, "port");
    int64_t number = port ? json_object_get_int64(port) :
                      smtp ? (endpoint->implicit ? 465 : 587) : (endpoint->implicit ? 993 : 143);
    if ((port && !json_object_is_type(port, json_type_int)) || number < 1 || number > 65535)
        return fail(error, "invalid mail endpoint port");
    endpoint->port = (unsigned)number;
    endpoint->host = strdup(host);
    endpoint->username = strdup(username ? username : account);
    endpoint->password = password ? strdup(password) : NULL;
    return endpoint->host && endpoint->username && (oauth || endpoint->password)
           ? 0 : fail(error, "cannot retain mail endpoint configuration");
}

static int digest(const void *data, size_t length, char result[65])
{
    unsigned char bytes[32];
    unsigned count = 0;
    if (EVP_Digest(data, length, bytes, &count, EVP_sha256(), NULL) != 1 || count != sizeof bytes)
        return -1;
    for (size_t i = 0; i < sizeof bytes; i++)
        snprintf(result + i * 2, 3, "%02x", bytes[i]);
    return 0;
}

static int identity_digest(const char *const *values, size_t count, char result[65])
{
    json_object *identity = json_object_new_array();
    for (size_t i = 0; identity && i < count; i++) {
        json_object *value = json_object_new_string(values[i]);
        if (!value || json_object_array_add(identity, value)) {
            json_object_put(value);
            json_object_put(identity);
            identity = NULL;
        }
    }
    const char *serialized = identity ? json_object_to_json_string_ext(identity, JSON_C_TO_STRING_PLAIN) : NULL;
    int status = !serialized || digest(serialized, strlen(serialized), result);
    json_object_put(identity);
    return status ? -1 : 0;
}

Mailbox *mailbox_open(json_object *config, BridgeError *error)
{
    const char *account = string_value(config, "account");
    const char *recipient = string_value(config, "dotmail");
    const char *authserv = string_value(config, "authserv_id");
    if (!configured_address(account) || !configured_address(recipient) ||
        !clean(authserv) || strpbrk(authserv, " ;\t()")) {
        fail(error, "invalid account, recipient or trusted authentication service");
        return NULL;
    }
    Mailbox *mailbox = calloc(1, sizeof *mailbox);
    if (!mailbox)
        return NULL;
    mailbox->wake[0] = mailbox->wake[1] = -1;
    if (pthread_mutex_init(&mailbox->interrupt_mutex, NULL)) {
        free(mailbox);
        return NULL;
    }
    mailbox->account = strdup(account);
    mailbox->dotmail = strdup(recipient);
    mailbox->authserv = strdup(authserv);
    const char *folder = string_value(json_field(config, "imap"), "mailbox");
    const char *sent = string_value(config, "sent_mailbox");
    const char *ca = string_value(config, "ca_file");
    mailbox->folder = strdup(folder ? folder : "INBOX");
    mailbox->sent_folder = strdup(sent ? sent : "Sent");
    mailbox->ca_file = ca ? strdup(ca) : NULL;
    json_object *oauth = json_field(config, "oauth2");
    int rc = !mailbox->account || !mailbox->dotmail || !mailbox->authserv ||
             !mailbox->folder || !mailbox->sent_folder || (ca && !mailbox->ca_file);
    if (!rc)
        rc = endpoint_open(&mailbox->incoming, json_field(config, "imap"), account, 0, oauth != NULL, error) ||
             endpoint_open(&mailbox->outgoing, json_field(config, "smtp"), account, 1, oauth != NULL, error);
    if (!rc) {
        char incoming_port[6], outgoing_port[6];
        snprintf(incoming_port, sizeof incoming_port, "%u", mailbox->incoming.port);
        snprintf(outgoing_port, sizeof outgoing_port, "%u", mailbox->outgoing.port);
        const char *values[] = {account, recipient, mailbox->incoming.host, mailbox->folder,
                                mailbox->outgoing.host,
                                mailbox->incoming.username, mailbox->outgoing.username,
                                incoming_port, outgoing_port,
                                mailbox->incoming.implicit ? "implicit" : "starttls",
                                mailbox->outgoing.implicit ? "implicit" : "starttls"};
        rc = identity_digest(values, sizeof values / sizeof values[0], mailbox->identity);
        if (!rc && oauth) {
            const char *credentials[] = {account, mailbox->incoming.host, incoming_port,
                mailbox->incoming.username, mailbox->incoming.implicit ? "implicit" : "starttls",
                mailbox->outgoing.host, outgoing_port, mailbox->outgoing.username,
                mailbox->outgoing.implicit ? "implicit" : "starttls"};
            char credential_identity[65];
            rc = identity_digest(credentials, sizeof credentials / sizeof credentials[0], credential_identity);
            if (!rc) {
                mailbox->oauth = mailbox_oauth_open(oauth, credential_identity, error);
                rc = !mailbox->oauth;
            }
        }
    }
    if (!rc)
        rc = pipe(mailbox->wake);
    if (!rc) {
        for (size_t i = 0; i < 2; i++)
            if (fcntl(mailbox->wake[i], F_SETFD, FD_CLOEXEC) < 0 ||
                fcntl(mailbox->wake[i], F_SETFL, O_NONBLOCK) < 0)
                rc = -1;
    }
    if (rc) {
        mailbox_close(mailbox);
        if (!error || !error->reason)
            fail(error, "cannot initialize mail backend");
        return NULL;
    }
    return mailbox;
}

static void disconnect_imap(Mailbox *mailbox)
{
    pthread_mutex_lock(&mailbox->interrupt_mutex);
    mailimap *session = mailbox->imap;
    mailbox->imap = NULL;
    mailbox->cancel_stream = NULL;
    pthread_mutex_unlock(&mailbox->interrupt_mutex);
    if (session)
        mailimap_free(session);
    free(mailbox->selected);
    mailbox->selected = NULL;
    mailbox->idle_announced = 0;
}

void mailbox_close(Mailbox *mailbox)
{
    if (!mailbox)
        return;
    disconnect_imap(mailbox);
    spool_close(mailbox->accepted_source);
    if (mailbox->smtp)
        curl_easy_cleanup(mailbox->smtp);
    if (mailbox->smtp_multi)
        curl_multi_cleanup(mailbox->smtp_multi);
    mailbox_oauth_close(mailbox->oauth);
    endpoint_clear(&mailbox->incoming);
    endpoint_clear(&mailbox->outgoing);
    free(mailbox->account);
    free(mailbox->dotmail);
    free(mailbox->folder);
    free(mailbox->sent_folder);
    free(mailbox->authserv);
    free(mailbox->ca_file);
    for (size_t i = 0; i < 2; i++)
        if (mailbox->wake[i] >= 0)
            close(mailbox->wake[i]);
    pthread_mutex_destroy(&mailbox->interrupt_mutex);
    free(mailbox);
}

const char *mailbox_account(const Mailbox *mailbox) { return mailbox->account; }
const char *mailbox_dotmail(const Mailbox *mailbox) { return mailbox->dotmail; }
const char *mailbox_identity(const Mailbox *mailbox) { return mailbox->identity; }
int64_t mailbox_sent_ms(const Mailbox *mailbox) { return mailbox->sent_ms; }
void mailbox_use_spool_pool(Mailbox *mailbox, SpoolPool *pool) { mailbox->pool = pool; }

void mailbox_use_tls_cache(Mailbox *mailbox, CURLSH *cache)
{
    mailbox->cache = cache;
    mailbox_oauth_use_tls_cache(mailbox->oauth, cache);
}

void mailbox_before_submit(Mailbox *mailbox, MailboxSubmit callback, void *context)
{
    mailbox->submit = callback;
    mailbox->submit_context = context;
}

void mailbox_while_running(Mailbox *mailbox, MailboxRunning callback, void *context)
{
    mailbox->running = callback;
    mailbox->running_context = context;
}

void mailbox_while_warming(Mailbox *mailbox, MailboxRunning callback, void *context)
{
    mailbox->warm_running = callback;
    mailbox->warm_context = context;
}

void mailbox_on_notice(Mailbox *mailbox, MailboxNotice callback, void *context)
{
    mailbox->notice = callback;
    mailbox->notice_context = context;
}

static void notice_mailbox(Mailbox *mailbox)
{
    if (mailbox->notice && still_running(mailbox))
        mailbox->notice(mailbox->notice_context);
}

int mailbox_ensure_token(Mailbox *mailbox, BridgeError *error)
{
    return mailbox->oauth ? mailbox_oauth_ensure(mailbox->oauth, error) : 0;
}

int64_t mailbox_refresh_at(const Mailbox *mailbox)
{
    int64_t token_at = mailbox->oauth ? mailbox_oauth_refresh_at(mailbox->oauth) : INT64_MAX;
    return token_at < mailbox->warm_at ? token_at : mailbox->warm_at;
}

double mailbox_retry_at(const Mailbox *mailbox)
{
    return mailbox->oauth ? mailbox_oauth_retry_at(mailbox->oauth) : 0;
}

static void tls_name(struct mailstream_ssl_context *context, void *data)
{
    Mailbox *mailbox = data;
    mailstream_ssl_set_server_name(context, mailbox->incoming.host);
}

/* libEtPan provides peer DER certificates across its TLS backends. Verify the
   chain and peer identity before transmitting any account credential. */
static int verify_peer(Mailbox *mailbox, mailstream *stream, BridgeError *error)
{
    carray *chain = mailstream_get_certificate_chain(stream);
    X509_STORE *store = X509_STORE_new();
    X509_STORE_CTX *verify = X509_STORE_CTX_new();
    STACK_OF(X509) *certs = sk_X509_new_null();
    int ok = chain && carray_count(chain) && store && verify && certs;
    if (ok)
        ok = mailbox->ca_file ? X509_STORE_load_locations(store, mailbox->ca_file, NULL) == 1
                             : X509_STORE_set_default_paths(store) == 1;
    for (unsigned i = 0; ok && i < carray_count(chain); i++) {
        MMAPString *der = carray_get(chain, i);
        const unsigned char *encoded = (const unsigned char *)der->str;
        X509 *cert = der->len <= LONG_MAX ? d2i_X509(NULL, &encoded, (long)der->len) : NULL;
        if (!cert || encoded != (const unsigned char *)der->str + der->len || !sk_X509_push(certs, cert)) {
            X509_free(cert);
            ok = 0;
        }
    }
    if (ok)
        ok = X509_STORE_CTX_init(verify, store, sk_X509_value(certs, 0), certs) == 1;
    if (ok) {
        X509_VERIFY_PARAM *params = X509_STORE_CTX_get0_param(verify);
        unsigned char address[16];
        int ip = inet_pton(AF_INET, mailbox->incoming.host, address) == 1 ||
                 inet_pton(AF_INET6, mailbox->incoming.host, address) == 1;
        X509_VERIFY_PARAM_set_hostflags(params, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        ok = (ip ? X509_VERIFY_PARAM_set1_ip_asc(params, mailbox->incoming.host)
                 : X509_VERIFY_PARAM_set1_host(params, mailbox->incoming.host, 0)) == 1 &&
             X509_VERIFY_PARAM_set_purpose(params, X509_PURPOSE_SSL_SERVER) == 1 &&
             X509_verify_cert(verify) == 1;
    }
    if (chain)
        mailstream_certificate_chain_free(chain);
    sk_X509_pop_free(certs, X509_free);
    X509_STORE_CTX_free(verify);
    X509_STORE_free(store);
    return ok ? 0 : fail(error, "mail server certificate verification failed");
}

static int imap_result(Mailbox *mailbox, int status, BridgeError *error)
{
    if (status == MAILIMAP_NO_ERROR)
        return 0;
    disconnect_imap(mailbox);
    return bridge_error(error, "IMAP", 0, status, "mail command failed");
}

static int encode_folder(const char *folder, int utf8, Bytes *wire, BridgeError *error)
{
    const unsigned char *ascii = (const unsigned char *)folder;
    while (*ascii >= 32 && *ascii <= 126 && *ascii != '&')
        ascii++;
    if (!*ascii)
        return bytes_append(wire, folder, strlen(folder)) ? fail(error, "cannot retain mailbox name") : 0;
    iconv_t converter = iconv_open(utf8 ? "UTF-8" : "UTF-7-IMAP", "UTF-8");
    if (converter == (iconv_t)-1)
        return fail(error, "mailbox name conversion is unavailable");
    char *input = (char *)folder;
    size_t remaining = strlen(folder);
    int rc = 0;
    int flushing = 0;
    for (;;) {
        char output[256], *next = output;
        size_t capacity = sizeof output;
        size_t status = iconv(converter, flushing ? NULL : &input,
                              flushing ? NULL : &remaining, &next, &capacity);
        int conversion_error = errno;
        if (bytes_append(wire, output, (size_t)(next - output))) {
            rc = fail(error, "cannot retain mailbox name");
            break;
        }
        if (status == (size_t)-1 && conversion_error != E2BIG) {
            rc = fail(error, "mailbox name is not valid UTF-8");
            break;
        }
        if (status != (size_t)-1) {
            if (flushing)
                break;
            flushing = 1;
        }
    }
    iconv_close(converter);
    return rc;
}

static int select_folder(Mailbox *mailbox, const char *folder, BridgeError *error)
{
    if (mailbox->selected && !strcmp(mailbox->selected, folder))
        return 0;
    char *selected = strdup(folder);
    if (!selected)
        return fail(error, "cannot retain selected mailbox");
    char buffer[256];
    Bytes wire = {0};
    bytes_use_fixed(&wire, buffer, sizeof buffer);
    int rc = encode_folder(folder, mailimap_has_extension(mailbox->imap, "IMAP4rev2"), &wire, error);
    if (!rc)
        rc = imap_result(mailbox, mailimap_examine(mailbox->imap, (const char *)wire.data), error);
    bytes_clear(&wire);
    if (rc) {
        free(selected);
        return -1;
    }
    free(mailbox->selected);
    mailbox->selected = selected;
    return 0;
}

static int authentication_write(mailstream *stream, const void *data, size_t size)
{
    ssize_t written = mailstream_write(stream, data, size);
    return written >= 0 && (size_t)written == size ? MAILIMAP_NO_ERROR : MAILIMAP_ERROR_STREAM;
}

static int authenticate_oauth2(Mailbox *mailbox)
{
    mailimap *session = mailbox->imap;
    const char *username = mailbox->incoming.username;
    const char *token = mailbox_oauth_token(mailbox->oauth);
    if (session->imap_state != MAILIMAP_STATE_NON_AUTHENTICATED ||
        !token || strchr(username, '\1') || strchr(token, '\1'))
        return MAILIMAP_ERROR_LOGIN;
    Bytes credentials = {0}, encoded = {0};
    int rc = bytes_append(&credentials, "user=", 5) ||
             bytes_append(&credentials, username, strlen(username)) ||
             bytes_append(&credentials, "\1auth=Bearer ", 13) ||
             bytes_append(&credentials, token, strlen(token)) ||
             bytes_append(&credentials, "\1\1", 2) ||
             bytes_base64_encode(credentials.data, credentials.len, 0, 1, &encoded);
    if (credentials.data)
        OPENSSL_cleanse(credentials.data, credentials.len);
    bytes_clear(&credentials);
    if (rc) {
        if (encoded.data)
            OPENSSL_cleanse(encoded.data, encoded.len);
        bytes_clear(&encoded);
        return MAILIMAP_ERROR_MEMORY;
    }
    int sent_token = mailimap_has_extension(session, "SASL-IR") ||
                     mailimap_has_extension(session, "IMAP4rev2");
    int rejected = 0;
    mailstream *stream = session->imap_stream;
    mailstream_set_privacy(stream, 0);
    rc = mailimap_send_current_tag(session);
    if (!rc)
        rc = authentication_write(stream, "AUTHENTICATE XOAUTH2", sizeof("AUTHENTICATE XOAUTH2") - 1);
    if (!rc && sent_token) {
        rc = authentication_write(stream, " ", 1);
        if (!rc)
            rc = authentication_write(stream, encoded.data, encoded.len);
    }
    if (!rc)
        rc = authentication_write(stream, "\r\n", 2);
    if (!rc && mailstream_flush(stream) < 0)
        rc = MAILIMAP_ERROR_STREAM;
    while (!rc) {
        if (!still_running(mailbox)) {
            rc = MAILIMAP_ERROR_STREAM;
            break;
        }
        char *line = mailimap_read_line(session);
        if (!line) {
            rc = MAILIMAP_ERROR_STREAM;
            break;
        }
        if (line[0] == '+' && (line[1] == ' ' || line[1] == '\r' || line[1] == '\n' || !line[1])) {
            if (rejected) {
                rc = MAILIMAP_ERROR_PROTOCOL;
                break;
            }
            const char *challenge = line + 1;
            while (*challenge == ' ' || *challenge == '\t')
                challenge++;
            int empty_challenge = !*challenge || *challenge == '\r' || *challenge == '\n';
            if (!sent_token && empty_challenge) {
                rc = authentication_write(stream, encoded.data, encoded.len);
                sent_token = 1;
            } else {
                rejected = 1;
            }
            if (!rc)
                rc = authentication_write(stream, "\r\n", 2);
            if (!rc && mailstream_flush(stream) < 0)
                rc = MAILIMAP_ERROR_STREAM;
        } else if (line[0] == '*' && line[1] == ' ') {
            if (!strncasecmp(line + 2, "BYE", 3) &&
                (line[5] == ' ' || line[5] == '\r' || line[5] == '\n' || !line[5])) {
                rc = MAILIMAP_ERROR_FATAL;
                break;
            }
        } else {
            struct mailimap_response *response = NULL;
            struct mailimap_response *parsed = NULL;
            rc = mailimap_parse_response(session, &parsed);
            if (!rc)
                response = parsed;
            if (!rc) {
                int accepted = response && response->rsp_resp_done &&
                    response->rsp_resp_done->rsp_type == MAILIMAP_RESP_DONE_TYPE_TAGGED &&
                    response->rsp_resp_done->rsp_data.rsp_tagged &&
                    response->rsp_resp_done->rsp_data.rsp_tagged->rsp_cond_state &&
                    response->rsp_resp_done->rsp_data.rsp_tagged->rsp_cond_state->rsp_type ==
                        MAILIMAP_RESP_COND_STATE_OK;
                if (accepted && sent_token && !rejected)
                    session->imap_state = MAILIMAP_STATE_AUTHENTICATED;
                else
                    rc = MAILIMAP_ERROR_LOGIN;
            }
            if (response)
                mailimap_response_free(response);
            break;
        }
    }
    mailstream_set_privacy(stream, 1);
    OPENSSL_cleanse(encoded.data, encoded.len);
    bytes_clear(&encoded);
    return rc;
}

static int connect_imap(Mailbox *mailbox, BridgeError *error)
{
    if (mailbox->imap)
        return 0;
    if (!still_running(mailbox) || mailbox_ensure_token(mailbox, error))
        return -1;
    mailimap *session = mailimap_new(0, NULL);
    if (!session)
        return fail(error, "cannot allocate IMAP session");
    mailimap_set_timeout(session, 20);
    pthread_mutex_lock(&mailbox->interrupt_mutex);
    mailbox->imap = session;
    pthread_mutex_unlock(&mailbox->interrupt_mutex);
    int status = mailbox->incoming.implicit
                 ? mailimap_ssl_connect_with_callback(session, mailbox->incoming.host,
                                                       (uint16_t)mailbox->incoming.port, tls_name, mailbox)
                 : mailimap_socket_connect(session, mailbox->incoming.host, (uint16_t)mailbox->incoming.port);
    if (status != MAILIMAP_NO_ERROR_NON_AUTHENTICATED && status != MAILIMAP_NO_ERROR_AUTHENTICATED)
        return imap_result(mailbox, status, error);
    if (!mailbox->incoming.implicit &&
        imap_result(mailbox, mailimap_socket_starttls_with_callback(session, tls_name, mailbox), error))
        return -1;
    if (verify_peer(mailbox, session->imap_stream, error)) {
        disconnect_imap(mailbox);
        return -1;
    }
    pthread_mutex_lock(&mailbox->interrupt_mutex);
    mailbox->cancel_stream = session->imap_stream;
    pthread_mutex_unlock(&mailbox->interrupt_mutex);
    struct mailimap_capability_data *capabilities = NULL;
    status = mailimap_capability(session, &capabilities);
    if (!status && capabilities)
        mailimap_capability_data_free(capabilities);
    if (imap_result(mailbox, status, error))
        return -1;
    if (session->imap_state != MAILIMAP_STATE_AUTHENTICATED) {
        if (mailbox->oauth)
            status = authenticate_oauth2(mailbox);
        else if (mailimap_has_extension(session, "LOGINDISABLED"))
            status = mailimap_authenticate(session, "PLAIN", mailbox->incoming.host,
                                            NULL, NULL, mailbox->incoming.username,
                                            mailbox->incoming.username, mailbox->incoming.password, NULL);
        else
            status = mailimap_login(session, mailbox->incoming.username, mailbox->incoming.password);
        if (mailbox->oauth && status == MAILIMAP_ERROR_LOGIN)
            mailbox_oauth_invalidate(mailbox->oauth);
        if (imap_result(mailbox, status, error))
            return -1;
    }
    capabilities = NULL;
    status = mailimap_capability(session, &capabilities);
    if (!status && capabilities)
        mailimap_capability_data_free(capabilities);
    return imap_result(mailbox, status, error);
}

int mailbox_check(Mailbox *mailbox, BridgeError *error)
{
    return connect_imap(mailbox, error) || select_folder(mailbox, mailbox->folder, error) ? -1 : 0;
}

void mailbox_wake(Mailbox *mailbox)
{
    if (!mailbox)
        return;
    unsigned char byte = 1;
    if (mailbox->wake[1] >= 0) {
        ssize_t written = write(mailbox->wake[1], &byte, 1);
        (void)written;
    }
}

void mailbox_interrupt(Mailbox *mailbox)
{
    if (!mailbox)
        return;
    mailbox_wake(mailbox);
    pthread_mutex_lock(&mailbox->interrupt_mutex);
    if (mailbox->cancel_stream)
        mailstream_cancel(mailbox->cancel_stream);
    pthread_mutex_unlock(&mailbox->interrupt_mutex);
}

static int idle_arrival_line(const char *line)
{
    if (strncmp(line, "* ", 2))
        return 0;
    const char *number = line + 2;
    if (*number < '0' || *number > '9')
        return 0;
    while (*number >= '0' && *number <= '9')
        number++;
    return *number == ' ' && !strncasecmp(number + 1, "EXISTS", 6) &&
           (number[7] == '\r' || number[7] == '\n' || !number[7]);
}

static int idle_arrival_data(const struct mailimap_response_data *data)
{
    return data && data->rsp_type == MAILIMAP_RESP_DATA_TYPE_MAILBOX_DATA &&
           data->rsp_data.rsp_mailbox_data &&
           data->rsp_data.rsp_mailbox_data->mbd_type == MAILIMAP_MAILBOX_DATA_EXISTS;
}

static int begin_idle(Mailbox *mailbox, int *notified, BridgeError *error)
{
    mailimap *session = mailbox->imap;
    struct mailimap_parser_context *context = mailimap_parser_context_new(session);
    if (!context)
        return imap_result(mailbox, MAILIMAP_ERROR_MEMORY, error);
    session->imap_idle_timestamp = time(NULL);
    int status = mailimap_send_current_tag(session);
    if (!status && (mailstream_write(session->imap_stream, "IDLE\r\n", 6) != 6 ||
                    mailstream_flush(session->imap_stream) < 0 || !mailimap_read_line(session)))
        status = MAILIMAP_ERROR_STREAM;
    size_t index = 0;
    while (!status && still_running(mailbox)) {
        struct mailimap_response_data *data = NULL;
        status = mailimap_response_data_parse(session->imap_stream, session->imap_stream_buffer,
                                               context, &index, &data,
                                               session->imap_progr_rate, session->imap_progr_fun);
        if (!status) {
            if (idle_arrival_data(data)) {
                notice_mailbox(mailbox);
                *notified = 1;
            }
            if (data && data->rsp_type == MAILIMAP_RESP_DATA_TYPE_COND_BYE)
                status = MAILIMAP_ERROR_FATAL;
            mailimap_response_data_free(data);
            if (!status && index >= session->imap_stream_buffer->len &&
                !mailstream_read_line_append(session->imap_stream, session->imap_stream_buffer))
                status = MAILIMAP_ERROR_STREAM;
        } else if (status == MAILIMAP_ERROR_PARSE) {
            struct mailimap_continue_req *continuation = NULL;
            status = mailimap_continue_req_parse(session->imap_stream, session->imap_stream_buffer,
                                                  context, &index, &continuation,
                                                  session->imap_progr_rate, session->imap_progr_fun);
            if (!status && continuation)
                mailimap_continue_req_free(continuation);
            break;
        }
    }
    if (!still_running(mailbox))
        status = MAILIMAP_ERROR_STREAM;
    mailimap_parser_context_free(context);
    return imap_result(mailbox, status, error);
}

static int finish_idle(Mailbox *mailbox, int prefetched, int already_notified, BridgeError *error)
{
    mailimap *session = mailbox->imap;
    if (mailstream_write(session->imap_stream, "DONE\r\n", 6) != 6 ||
        mailstream_flush(session->imap_stream) < 0)
        return imap_result(mailbox, MAILIMAP_ERROR_STREAM, error);
    if (!prefetched && !mailimap_read_line(session))
        return imap_result(mailbox, MAILIMAP_ERROR_STREAM, error);
    const char *line = session->imap_stream_buffer->str;
    if (!strncasecmp(line, "* BYE", 5) &&
        (line[5] == ' ' || line[5] == '\r' || line[5] == '\n' || !line[5]))
        return imap_result(mailbox, MAILIMAP_ERROR_FATAL, error);
    struct mailimap_response *response = NULL;
    struct mailimap_response *parsed = NULL;
    int status = mailimap_parse_response(session, &parsed);
    if (!status)
        response = parsed;
    if (!status) {
        int additional = 0;
        for (clistiter *entry = response->rsp_cont_req_or_resp_data_list
                                  ? clist_begin(response->rsp_cont_req_or_resp_data_list) : NULL;
             entry; entry = clist_next(entry)) {
            const struct mailimap_cont_req_or_resp_data *part = clist_content(entry);
            if (part->rsp_type != MAILIMAP_RESP_RESP_DATA || !part->rsp_data.rsp_resp_data)
                continue;
            const struct mailimap_response_data *data = part->rsp_data.rsp_resp_data;
            if (!idle_arrival_data(data))
                continue;
            if (already_notified)
                already_notified = 0;
            else
                additional = 1;
        }
        const struct mailimap_response_done *done = response->rsp_resp_done;
        if (!done || done->rsp_type != MAILIMAP_RESP_DONE_TYPE_TAGGED || !done->rsp_data.rsp_tagged ||
            !done->rsp_data.rsp_tagged->rsp_cond_state ||
            done->rsp_data.rsp_tagged->rsp_cond_state->rsp_type != MAILIMAP_RESP_COND_STATE_OK)
            status = MAILIMAP_ERROR_EXTENSION;
        if (additional)
            notice_mailbox(mailbox);
    }
    if (response)
        mailimap_response_free(response);
    return imap_result(mailbox, status, error);
}

int mailbox_idle(Mailbox *mailbox, double seconds, BridgeError *error)
{
    if (mailbox_check(mailbox, error))
        return -1;
    if (!mailimap_has_idle(mailbox->imap) && !mailimap_has_extension(mailbox->imap, "IMAP4rev2"))
        return 1;
    if (!mailbox->idle_announced) {
        mailbox->idle_announced = 1;
        notice_mailbox(mailbox);
        return 0;
    }
    unsigned char bytes[64];
    while (read(mailbox->wake[0], bytes, sizeof bytes) > 0) { }
    if (!still_running(mailbox))
        return -1;
    int covered = 0;
    if (begin_idle(mailbox, &covered, error))
        return -1;
    /* Parse and notify before consuming the continuation, so an EXPUNGE followed
       by an equal EXISTS count still triggers a scan. */
    if (covered)
        return finish_idle(mailbox, 0, 0, error);
    if (mailbox->imap->imap_stream->read_buffer_len) {
        if (!mailimap_read_line(mailbox->imap))
            return imap_result(mailbox, MAILIMAP_ERROR_STREAM, error);
        int arrival = idle_arrival_line(mailbox->imap->imap_stream_buffer->str);
        if (arrival)
            notice_mailbox(mailbox);
        return finish_idle(mailbox, 1, arrival, error);
    }
    struct pollfd fds[] = {{mailimap_idle_get_fd(mailbox->imap), POLLIN, 0},
                           {mailbox->wake[0], POLLIN, 0}};
    double duration = seconds > 0 && seconds < 1500 ? seconds : 1500;
    double end = monotonic() + duration;
    int status;
    do {
        double remaining = end - monotonic();
        int timeout = remaining <= 0 ? 0 : remaining * 1000 >= INT_MAX ? INT_MAX : (int)(remaining * 1000);
        status = poll(fds, sizeof fds / sizeof fds[0], timeout);
    } while (status < 0 && errno == EINTR && still_running(mailbox));
    if (!still_running(mailbox) || (fds[1].revents & POLLIN)) {
        disconnect_imap(mailbox);
        return -1;
    }
    if (status < 0) {
        disconnect_imap(mailbox);
        return fail(error, "cannot wait for IMAP notification");
    }
    if (status > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
        if (!mailimap_read_line(mailbox->imap))
            return imap_result(mailbox, MAILIMAP_ERROR_STREAM, error);
        int arrival = idle_arrival_line(mailbox->imap->imap_stream_buffer->str);
        if (arrival)
            notice_mailbox(mailbox);
        return finish_idle(mailbox, 1, arrival, error);
    }
    return finish_idle(mailbox, 0, 0, error);
}

typedef struct {
    int found;
    uint32_t uid;
    size_t size;
    int64_t received_ms;
    Bytes headers;
    int date_seen, size_seen, headers_seen;
} Metadata;

static int64_t received_time(const struct mailimap_date_time *date)
{
    if (!date || date->dt_year < 1970 || date->dt_month < 1 || date->dt_month > 12 ||
        date->dt_day < 1 || date->dt_day > 31 || date->dt_hour < 0 || date->dt_hour > 23 ||
        date->dt_min < 0 || date->dt_min > 59 || date->dt_sec < 0 || date->dt_sec > 60)
        return 0;
    struct tm utc = {.tm_year = date->dt_year - 1900, .tm_mon = date->dt_month - 1,
                      .tm_mday = date->dt_day, .tm_hour = date->dt_hour,
                      .tm_min = date->dt_min, .tm_sec = date->dt_sec};
    time_t timestamp = timegm(&utc);
    int64_t zone = (int64_t)(date->dt_zone / 100) * 3600 + (date->dt_zone % 100) * 60;
    return timestamp > 0 && (uintmax_t)timestamp < (uintmax_t)(INT64_MAX / 1000) - 86400
           ? ((int64_t)timestamp - zone) * 1000 : 0;
}

static int add_fetch(struct mailimap_fetch_type *type, struct mailimap_fetch_att *attribute)
{
    if (!attribute)
        return -1;
    if (mailimap_fetch_type_new_fetch_att_list_add(type, attribute) != MAILIMAP_NO_ERROR) {
        mailimap_fetch_att_free(attribute);
        return -1;
    }
    return 0;
}

static int fetch_metadata(Mailbox *mailbox, uint32_t uid, Metadata *metadata, BridgeError *error)
{
    struct mailimap_set *set = mailimap_set_new_single(uid);
    struct mailimap_fetch_type *type = mailimap_fetch_type_new_fetch_att_list_empty();
    struct mailimap_section *header = mailimap_section_new_header();
    clist *result = NULL;
    int rc = !set || !type || !header;
    if (!rc) {
        struct mailimap_fetch_att *part = mailimap_fetch_att_new_body_peek_section(header);
        if (part)
            header = NULL;
        rc = add_fetch(type, part) || add_fetch(type, mailimap_fetch_att_new_uid()) ||
             add_fetch(type, mailimap_fetch_att_new_internaldate()) ||
             add_fetch(type, mailimap_fetch_att_new_rfc822_size());
    }
    if (!rc) {
        clist *received = NULL;
        int status = mailimap_uid_fetch(mailbox->imap, set, type, &received);
        /* libEtPan can leave a freed output pointer on failure. Ownership is
           transferred only by a successful call. */
        if (!status)
            result = received;
        rc = imap_result(mailbox, status, error);
    }
    for (clistiter *row = result ? clist_begin(result) : NULL; !rc && row; row = clist_next(row)) {
        struct mailimap_msg_att *message = clist_content(row);
        Metadata current = {0};
        for (clistiter *entry = clist_begin(message->att_list); entry; entry = clist_next(entry)) {
            struct mailimap_msg_att_item *item = clist_content(entry);
            if (!item || item->att_type != MAILIMAP_MSG_ATT_ITEM_STATIC || !item->att_data.att_static)
                continue;
            struct mailimap_msg_att_static *attribute = item->att_data.att_static;
            switch (attribute->att_type) {
            case MAILIMAP_MSG_ATT_UID:
                current.uid = attribute->att_data.att_uid;
                break;
            case MAILIMAP_MSG_ATT_INTERNALDATE:
                current.received_ms = received_time(attribute->att_data.att_internal_date);
                current.date_seen++;
                break;
            case MAILIMAP_MSG_ATT_RFC822_SIZE:
                current.size = attribute->att_data.att_rfc822_size;
                current.size_seen++;
                break;
            case MAILIMAP_MSG_ATT_BODY_SECTION: {
                struct mailimap_msg_att_body_section *body = attribute->att_data.att_body_section;
                current.headers_seen++;
                if (!body || !body->sec_body_part ||
                    bytes_append(&current.headers, body->sec_body_part, body->sec_length))
                    rc = fail(error, "cannot retain message headers");
                break;
            }
            }
        }
        if (!rc && current.uid != uid &&
            (current.date_seen || current.size_seen || current.headers_seen))
            rc = fail(error, "message metadata UID differs from request");
        if (!rc && current.uid == uid) {
            if (metadata->found || current.date_seen != 1 || current.size_seen != 1 ||
                current.headers_seen != 1 || !current.received_ms || !current.headers.len)
                rc = fail(error, "invalid IMAP message metadata");
            else {
                *metadata = current;
                metadata->found = 1;
                current.headers = (Bytes){0};
            }
        }
        bytes_clear(&current.headers);
    }
    if (result)
        mailimap_fetch_list_free(result);
    if (header)
        mailimap_section_free(header);
    if (type)
        mailimap_fetch_type_free(type);
    if (set)
        mailimap_set_free(set);
    return rc ? -1 : 0;
}

static json_object *message_headers(const Bytes *input, int *invalid)
{
    *invalid = 0;
    if (!input->len || !input->data || memchr(input->data, 0, input->len)) {
        *invalid = 1;
        return NULL;
    }
    json_object *headers = json_object_new_array();
    Bytes name = {0}, value = {0};
    size_t position = 0;
    int failed = !headers;
    while (!failed && position <= input->len) {
        size_t start = position;
        while (position < input->len && input->data[position] != '\n')
            position++;
        size_t length = position - start;
        if (length && input->data[start + length - 1] == '\r')
            length--;
        if (position < input->len)
            position++;
        else
            position = input->len + 1;
        const uint8_t *line = input->data + start;
        if (memchr(line, '\r', length)) {
            *invalid = failed = 1;
            break;
        }
        int continuation = length && (line[0] == ' ' || line[0] == '\t');
        if (!continuation && name.len) {
            json_object *entry = json_object_new_object();
            json_object *n = json_object_new_string_len((const char *)name.data, (int)name.len);
            json_object *v = value.len <= INT_MAX ? json_object_new_string_len((const char *)value.data,
                                                                             (int)value.len) : NULL;
            if (!entry || !n || !v) {
                json_object_put(entry);
                json_object_put(n);
                json_object_put(v);
                failed = 1;
                break;
            }
            if (json_object_object_add(entry, "name", n)) {
                json_object_put(entry);
                json_object_put(n);
                json_object_put(v);
                failed = 1;
                break;
            }
            if (json_object_object_add(entry, "value", v)) {
                json_object_put(entry);
                json_object_put(v);
                failed = 1;
                break;
            }
            if (json_object_array_add(headers, entry)) {
                json_object_put(entry);
                failed = 1;
                break;
            }
            name.len = value.len = 0;
        }
        if (!length)
            break;
        if (continuation) {
            if (!name.len) {
                *invalid = failed = 1;
            } else if (bytes_append(&value, " ", 1))
                failed = 1;
        } else {
            const uint8_t *colon = memchr(line, ':', length);
            if (!colon || colon == line || (size_t)(colon - line) > INT_MAX) {
                *invalid = failed = 1;
                break;
            }
            for (const uint8_t *p = line; p != colon; p++)
                if (*p <= 32 || *p >= 127)
                    *invalid = failed = 1;
            if (bytes_append(&name, line, (size_t)(colon - line)))
                failed = 1;
            length -= (size_t)(colon + 1 - line);
            line = colon + 1;
        }
        while (length && (*line == ' ' || *line == '\t')) {
            line++;
            length--;
        }
        if (bytes_append(&value, line, length))
            failed = 1;
    }
    bytes_clear(&name);
    bytes_clear(&value);
    if (failed) {
        json_object_put(headers);
        return NULL;
    }
    return headers;
}

static int authenticated(Mailbox *mailbox, const Bytes *raw_headers, BridgeError *error)
{
    int invalid = 0;
    json_object *headers = message_headers(raw_headers, &invalid);
    if (!headers && !invalid)
        return fail(error, "cannot parse message headers");
    int valid = headers && mail_headers_authenticated(headers, mailbox->account,
                                                       mailbox->dotmail, mailbox->authserv);
    json_object_put(headers);
    return valid;
}

typedef struct {
    Mailbox *mailbox;
    Spool *source;
    BridgeError *error;
    int failed;
    EVP_MD_CTX *sha256;
} Download;

static bool receive_literal(int type, struct mailimap_msg_att_body_section *section,
                            const char *bytes, size_t length, void *context)
{
    (void)type;
    (void)section;
    Download *download = context;
    if (!still_running(download->mailbox) ||
        spool_append(download->source, bytes, length, download->error) ||
        EVP_DigestUpdate(download->sha256, bytes, length) != 1) {
        download->failed = 1;
        return false;
    }
    return true;
}

static int original_key(uint32_t validity, uint32_t uid, char key[97])
{
    int count = snprintf(key, 97, "imap-%" PRIu32 "-%" PRIu32, validity, uid);
    return count > 0 && count < 97 ? 0 : -1;
}

static int finish_digest(EVP_MD_CTX *context, char hash[65], BridgeError *error)
{
    unsigned char bytes[32];
    unsigned length = 0;
    if (EVP_DigestFinal_ex(context, bytes, &length) != 1 || length != sizeof bytes)
        return fail(error, "cannot finalize original message digest");
    for (size_t i = 0; i < sizeof bytes; i++)
        snprintf(hash + i * 2, 3, "%02x", bytes[i]);
    return 0;
}

static int source_digest(Spool *source, char hash[65], BridgeError *error)
{
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    int rc = !context || EVP_DigestInit_ex(context, EVP_sha256(), NULL) != 1;
    unsigned char buffer[65536];
    for (size_t offset = 0; !rc && offset < spool_length(source);) {
        size_t count = 0;
        rc = spool_read(source, offset, buffer, sizeof buffer, &count, error);
        if (!rc && (!count || EVP_DigestUpdate(context, buffer, count) != 1))
            rc = fail(error, "cannot hash original message");
        offset += count;
    }
    if (!rc)
        rc = finish_digest(context, hash, error);
    EVP_MD_CTX_free(context);
    return rc ? -1 : 0;
}

static int source_headers_match(Spool *source, const Bytes *headers, BridgeError *error)
{
    if (headers->len > spool_length(source))
        return 0;
    unsigned char buffer[65536];
    for (size_t offset = 0; offset < headers->len;) {
        size_t count = 0, remaining = headers->len - offset;
        if (spool_read(source, offset, buffer, remaining < sizeof buffer ? remaining : sizeof buffer,
                         &count, error))
            return -1;
        if (!count || memcmp(buffer, headers->data + offset, count))
            return 0;
        offset += count;
    }
    return 1;
}

static Spool *fetch_original(Mailbox *mailbox, uint32_t validity, uint32_t uid,
                              size_t size, const Bytes *headers, char hash[65], BridgeError *error)
{
    char key[97];
    if (!mailbox->pool || original_key(validity, uid, key)) {
        fail(error, "original message staging is unavailable");
        return NULL;
    }
    Spool *source = spool_open(mailbox->pool, key, size, error);
    if (!source)
        return source;
    if (spool_is_ready(source)) {
        int matches = source_headers_match(source, headers, error);
        int rc = matches != 1 || source_digest(source, hash, error);
        if (matches == 0)
            fail(error, "retained original differs from authenticated headers");
        if (rc) {
            spool_close(source);
            return NULL;
        }
        return source;
    }
    struct mailimap_set *set = mailimap_set_new_single(uid);
    struct mailimap_section *section = mailimap_section_new(NULL);
    struct mailimap_fetch_att *part = section ? mailimap_fetch_att_new_body_peek_section(section) : NULL;
    if (!part && section)
        mailimap_section_free(section);
    struct mailimap_fetch_type *type = mailimap_fetch_type_new_fetch_att_list_empty();
    clist *result = NULL;
    int rc = !set || !type || !part;
    if (!rc) {
        rc = add_fetch(type, part);
        part = NULL;
        if (!rc)
            rc = add_fetch(type, mailimap_fetch_att_new_uid());
    }
    if (part)
        mailimap_fetch_att_free(part);
    Download download = {.mailbox = mailbox, .source = source, .error = error,
                          .sha256 = EVP_MD_CTX_new()};
    if (!download.sha256 || EVP_DigestInit_ex(download.sha256, EVP_sha256(), NULL) != 1)
        rc = fail(error, "cannot initialize original message digest");
    if (!rc) {
        mailimap_set_msg_body_handler(mailbox->imap, receive_literal, &download);
        clist *received = NULL;
        int status = mailimap_uid_fetch(mailbox->imap, set, type, &received);
        if (!status)
            result = received;
        if (mailbox->imap)
            mailimap_set_msg_body_handler(mailbox->imap, NULL, NULL);
        rc = imap_result(mailbox, status, error);
        if (download.failed) {
            disconnect_imap(mailbox);
            rc = -1;
        }
    }
    int target_bodies = 0, total_bodies = 0;
    for (clistiter *row = !rc && result ? clist_begin(result) : NULL; row; row = clist_next(row)) {
        struct mailimap_msg_att *message = clist_content(row);
        uint32_t response_uid = 0;
        int bodies = 0;
        for (clistiter *entry = clist_begin(message->att_list); entry; entry = clist_next(entry)) {
            struct mailimap_msg_att_item *item = clist_content(entry);
            if (item->att_type != MAILIMAP_MSG_ATT_ITEM_STATIC || !item->att_data.att_static)
                continue;
            struct mailimap_msg_att_static *value = item->att_data.att_static;
            if (value->att_type == MAILIMAP_MSG_ATT_UID)
                response_uid = value->att_data.att_uid;
            if (value->att_type == MAILIMAP_MSG_ATT_BODY_SECTION)
                bodies++;
        }
        total_bodies += bodies;
        if (response_uid == uid)
            target_bodies += bodies;
    }
    int invalid = !rc && (target_bodies != 1 || total_bodies != 1 || spool_length(source) != size);
    if (invalid)
        rc = fail(error, "original IMAP response does not match requested UID and length");
    if (result)
        mailimap_fetch_list_free(result);
    if (type)
        mailimap_fetch_type_free(type);
    if (set)
        mailimap_set_free(set);
    if (!rc)
        rc = finish_digest(download.sha256, hash, error);
    EVP_MD_CTX_free(download.sha256);
    if (!rc)
        rc = spool_seal(source, error);
    if (!rc) {
        int matches = source_headers_match(source, headers, error);
        if (matches != 1) {
            invalid = matches == 0;
            rc = matches < 0 ? -1 : fail(error, "original message headers differ from authenticated metadata");
        }
    }
    if (!rc)
        rc = spool_keep(source, error);
    if (rc) {
        if (!invalid)
            (void)spool_keep(source, error);
        spool_close(source);
        if (invalid)
            (void)spool_forget(mailbox->pool, key, error);
        return NULL;
    }
    return source;
}

static int parse_counter(const char **input, char delimiter, uint32_t *value)
{
    const char *text = *input;
    uint32_t result = 0;
    if (*text < '0' || *text > '9')
        return -1;
    while (*text >= '0' && *text <= '9') {
        unsigned digit = (unsigned)(*text++ - '0');
        if (result > (UINT32_MAX - digit) / 10)
            return -1;
        result = result * 10 + digit;
    }
    if (*text != delimiter)
        return -1;
    *value = result;
    *input = text + (delimiter != 0);
    return 0;
}

static int source_parts(const char *source_id, uint32_t *validity, uint32_t *uid, char hash[65])
{
    if (!source_id || strncmp(source_id, "imap:", 5))
        return -1;
    const char *tail = source_id + 5;
    if (parse_counter(&tail, ':', validity) || parse_counter(&tail, ':', uid) ||
        !*validity || !*uid || strlen(tail) != 64 ||
        strspn(tail, "0123456789abcdef") != 64)
        return -1;
    memcpy(hash, tail, 65);
    return 0;
}

int mailbox_source_key(const char *source_id, char key[97])
{
    uint32_t validity = 0, uid = 0;
    char hash[65];
    return source_parts(source_id, &validity, &uid, hash) || original_key(validity, uid, key) ? -1 : 0;
}

static int search_mail(Mailbox *mailbox, uint32_t after, const char *message_id,
                        clist **result, BridgeError *error)
{
    *result = NULL;
    struct mailimap_search_key *keys = mailimap_search_key_new_multiple_empty();
    struct mailimap_set *range = mailimap_set_new_interval(after == UINT32_MAX ? after : after + 1, 0);
    struct mailimap_search_key *uids = range ? mailimap_search_key_new_uid(range) : NULL;
    if (!uids && range)
        mailimap_set_free(range);
    char *value = strdup(message_id ? message_id : mailbox->dotmail);
    char *field = message_id ? strdup("Message-ID") : NULL;
    struct mailimap_search_key *filter = value && (!message_id || field)
        ? message_id ? mailimap_search_key_new_header(field, value) : mailimap_search_key_new_from(value)
        : NULL;
    if (!filter) {
        free(value);
        free(field);
    }
    int rc = !keys || !uids || !filter;
    if (!rc) {
        rc = mailimap_search_key_multiple_add(keys, uids) != MAILIMAP_NO_ERROR;
        if (!rc)
            uids = NULL;
        if (!rc) {
            rc = mailimap_search_key_multiple_add(keys, filter) != MAILIMAP_NO_ERROR;
            if (!rc)
                filter = NULL;
        }
    }
    if (!rc) {
        /* SEARCH detaches its result before checking the tagged response.
           The caller owns any returned list, including on NO or BAD. */
        int status = mailimap_uid_search(mailbox->imap, NULL, keys, result);
        rc = imap_result(mailbox, status, error);
    }
    if (uids)
        mailimap_search_key_free(uids);
    if (filter)
        mailimap_search_key_free(filter);
    if (keys)
        mailimap_search_key_free(keys);
    return rc ? -1 : 0;
}

static int compare_uid(const void *left, const void *right)
{
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

static int ordered_uids(clist *list, uint32_t **values, size_t *count, BridgeError *error)
{
    *values = NULL;
    *count = list ? clist_count(list) : 0;
    if (!*count)
        return 0;
    if (*count > SIZE_MAX / sizeof **values || !(*values = malloc(*count * sizeof **values)))
        return fail(error, "cannot retain message UID list");
    size_t position = 0;
    for (clistiter *item = clist_begin(list); item && position < *count; item = clist_next(item))
        (*values)[position++] = *(uint32_t *)clist_content(item);
    *count = position;
    qsort(*values, *count, sizeof **values, compare_uid);
    return 0;
}

int mailbox_scan(Mailbox *mailbox, const char *saved_cursor, int64_t start_ms,
                  MailboxAccept accept, void *context, char **next_cursor, BridgeError *error)
{
    *next_cursor = NULL;
    if (mailbox_check(mailbox, error))
        return -1;
    uint32_t validity = mailbox->imap->imap_selection_info->sel_uidvalidity;
    uint32_t previous = 0, through = 0;
    if (saved_cursor) {
        const char *tail = saved_cursor;
        if (parse_counter(&tail, ':', &previous) || parse_counter(&tail, 0, &through))
            return fail(error, "invalid saved IMAP cursor");
    }
    if (!validity)
        return fail(error, "server did not provide UIDVALIDITY");
    if (previous != validity)
        through = 0;
    clist *matches = NULL;
    int rc = search_mail(mailbox, through, NULL, &matches, error);
    uint32_t *uids = NULL;
    size_t count = 0;
    if (!rc)
        rc = ordered_uids(matches, &uids, &count, error);
    if (matches)
        mailimap_search_result_free(matches);
    for (size_t i = 0; !rc && i < count && still_running(mailbox); i++) {
        if (!uids[i] || uids[i] <= through)
            continue;
        Metadata metadata = {0};
        rc = fetch_metadata(mailbox, uids[i], &metadata, error);
        int allowed = !rc && metadata.found && metadata.received_ms / 1000 >= start_ms / 1000
                      ? authenticated(mailbox, &metadata.headers, error) : 0;
        if (allowed < 0)
            rc = -1;
        if (allowed > 0) {
            if (!metadata.received_ms) {
                rc = fail(error, "invalid message receive timestamp");
                break;
            }
            char hash[65], id[111], key[70];
            Spool *source = fetch_original(mailbox, validity, uids[i], metadata.size, &metadata.headers, hash, error);
            rc = !source;
            if (!rc) {
                snprintf(id, sizeof id, "imap:%" PRIu32 ":%" PRIu32 ":%s", validity, uids[i], hash);
                snprintf(key, sizeof key, "imap:%s", hash);
            }
            if (!rc) {
                mailbox->accepted_source = source;
                memcpy(mailbox->accepted_id, id, strlen(id) + 1);
                rc = accept(context, id, key, metadata.received_ms, error);
                spool_close(mailbox->accepted_source);
                mailbox->accepted_source = NULL;
                mailbox->accepted_id[0] = 0;
            } else {
                spool_close(source);
            }
        }
        bytes_clear(&metadata.headers);
        if (!rc)
            through = uids[i];
    }
    free(uids);
    if (!still_running(mailbox))
        return fail(error, "mail synchronization interrupted");
    if (!rc) {
        char cursor[24];
        snprintf(cursor, sizeof cursor, "%" PRIu32 ":%" PRIu32, validity, through);
        *next_cursor = strdup(cursor);
        if (!*next_cursor)
            rc = fail(error, "cannot retain IMAP cursor");
    }
    return rc ? -1 : 0;
}

int mailbox_read_reply(Mailbox *mailbox, const char *source_id, Reply *reply, BridgeError *error)
{
    uint32_t validity = 0, uid = 0;
    char hash[65], key[97];
    if (source_parts(source_id, &validity, &uid, hash) || original_key(validity, uid, key) || !mailbox->pool)
        return fail(error, "invalid original message reference");
    int already_verified = mailbox->accepted_source && !strcmp(source_id, mailbox->accepted_id);
    Spool *source;
    if (already_verified) {
        source = mailbox->accepted_source;
        mailbox->accepted_source = NULL;
    } else {
        source = spool_open(mailbox->pool, key, SIZE_MAX, error);
    }
    if (!source)
        return -1;
    if (!spool_is_ready(source)) {
        spool_close(source);
        if (mailbox_check(mailbox, error))
            return -1;
        uint32_t current = mailbox->imap->imap_selection_info->sel_uidvalidity;
        if (current != validity)
            return fail(error, "original mailbox identity changed; retaining pending delivery");
        Metadata metadata = {0};
        int rc = fetch_metadata(mailbox, uid, &metadata, error);
        int allowed = !rc && metadata.found ? authenticated(mailbox, &metadata.headers, error) : 0;
        if (allowed < 0)
            rc = -1;
        if (rc)
        {
            bytes_clear(&metadata.headers);
            return -1;
        }
        if (!allowed) {
            bytes_clear(&metadata.headers);
            return fail(error, "original message is unavailable or no longer authenticated");
        }
        char downloaded_hash[65];
        source = fetch_original(mailbox, validity, uid, metadata.size, &metadata.headers, downloaded_hash, error);
        bytes_clear(&metadata.headers);
        if (!source)
            return -1;
        if (strcmp(downloaded_hash, hash)) {
            spool_close(source);
            return fail(error, "downloaded original message content differs");
        }
        already_verified = 1;
    }
    char actual[65];
    int rc = !already_verified && (source_digest(source, actual, error) || strcmp(actual, hash));
    if (rc) {
        spool_close(source);
        return fail(error, "original message content differs");
    }
    rc = mail_parse_original(source, reply, error);
    if (!reply->raw_source)
        spool_close(source);
    return rc;
}

int mailbox_fetch_staged(Mailbox *mailbox, const char *source_id, const Attachment *file,
                          Spool *destination, BridgeError *error)
{
    (void)mailbox;
    (void)source_id;
    if (file->id)
        return fail(error, "invalid original attachment reference");
    return mail_decode_attachment(file, destination, error);
}

typedef struct {
    Mailbox *mailbox;
    MailMime *message;
    size_t position;
    int begun;
    BridgeError *error;
    int failed;
} Upload;

static size_t upload_mime(char *output, size_t size, size_t count, void *context)
{
    Upload *upload = context;
    if (size && count > SIZE_MAX / size)
        return CURL_READFUNC_ABORT;
    if (!still_running(upload->mailbox))
        return CURL_READFUNC_ABORT;
    if (!upload->begun) {
        if (upload->mailbox->submit &&
            upload->mailbox->submit(upload->mailbox->submit_context, upload->error)) {
            upload->failed = 1;
            return CURL_READFUNC_ABORT;
        }
        upload->begun = 1;
    }
    size_t length = 0;
    if (mail_mime_read(upload->message, upload->position, output, size * count, &length, upload->error)) {
        upload->failed = 1;
        return CURL_READFUNC_ABORT;
    }
    upload->position += length;
    return length;
}

static int upload_progress(void *context, curl_off_t download_total, curl_off_t downloaded,
                             curl_off_t upload_total, curl_off_t uploaded)
{
    (void)download_total;
    (void)downloaded;
    (void)upload_total;
    (void)uploaded;
    Mailbox *mailbox = context;
    return !still_running(mailbox);
}

static int no_rewind(void *context, curl_off_t offset, int origin)
{
    (void)context;
    (void)offset;
    (void)origin;
    return CURL_SEEKFUNC_CANTSEEK;
}

static CURLU *smtp_url(Mailbox *mailbox)
{
    CURLU *url = curl_url();
    char port[6];
    snprintf(port, sizeof port, "%u", mailbox->outgoing.port);
    if (url && (curl_url_set(url, CURLUPART_SCHEME, mailbox->outgoing.implicit ? "smtps" : "smtp", 0) ||
                curl_url_set(url, CURLUPART_HOST, mailbox->outgoing.host, 0) ||
                curl_url_set(url, CURLUPART_PORT, port, 0))) {
        curl_url_cleanup(url);
        url = NULL;
    }
    return url;
}

static int smtp_options(Mailbox *mailbox, CURLU *url, BridgeError *error)
{
    if (!mailbox->smtp)
        mailbox->smtp = curl_easy_init();
    if (!mailbox->smtp_multi)
        mailbox->smtp_multi = curl_multi_init();
    if (!mailbox->smtp || !mailbox->smtp_multi)
        return fail(error, "cannot allocate SMTP connection");
    CURL *smtp = mailbox->smtp;
    curl_easy_reset(smtp);
    if (curl_easy_setopt(smtp, CURLOPT_CURLU, url) ||
        curl_easy_setopt(smtp, CURLOPT_NOSIGNAL, 1L) ||
        curl_easy_setopt(smtp, CURLOPT_CONNECTTIMEOUT_MS, 20000L) ||
        curl_easy_setopt(smtp, CURLOPT_LOW_SPEED_LIMIT, 1L) ||
        curl_easy_setopt(smtp, CURLOPT_LOW_SPEED_TIME, 60L) ||
        curl_easy_setopt(smtp, CURLOPT_SSL_VERIFYPEER, 1L) ||
        curl_easy_setopt(smtp, CURLOPT_SSL_VERIFYHOST, 2L) ||
        curl_easy_setopt(smtp, CURLOPT_USE_SSL, (long)CURLUSESSL_ALL) ||
        curl_easy_setopt(smtp, CURLOPT_CAINFO, mailbox->ca_file) ||
        curl_easy_setopt(smtp, CURLOPT_SHARE, mailbox->cache) ||
        curl_easy_setopt(smtp, CURLOPT_TCP_KEEPALIVE, 1L) ||
        curl_easy_setopt(smtp, CURLOPT_TCP_KEEPIDLE, 60L) ||
        curl_easy_setopt(smtp, CURLOPT_TCP_KEEPINTVL, 60L) ||
        curl_easy_setopt(smtp, CURLOPT_MAXAGE_CONN, 3600L) ||
        curl_easy_setopt(smtp, CURLOPT_USERNAME, mailbox->outgoing.username) ||
        curl_easy_setopt(smtp, CURLOPT_NOPROGRESS, 0L) ||
        curl_easy_setopt(smtp, CURLOPT_XFERINFOFUNCTION, upload_progress) ||
        curl_easy_setopt(smtp, CURLOPT_XFERINFODATA, mailbox))
        return fail(error, "cannot initialize SMTP request");
    if (mailbox->oauth) {
        if (curl_easy_setopt(smtp, CURLOPT_XOAUTH2_BEARER, mailbox_oauth_token(mailbox->oauth)) ||
            curl_easy_setopt(smtp, CURLOPT_LOGIN_OPTIONS, "AUTH=XOAUTH2"))
            return fail(error, "cannot initialize SMTP OAuth authentication");
    } else if (curl_easy_setopt(smtp, CURLOPT_PASSWORD, mailbox->outgoing.password)) {
        return fail(error, "cannot initialize SMTP authentication");
    }
    return 0;
}

static CURLcode smtp_perform(Mailbox *mailbox)
{
    if (curl_multi_add_handle(mailbox->smtp_multi, mailbox->smtp) != CURLM_OK)
        return CURLE_FAILED_INIT;
    CURLcode result = CURLE_FAILED_INIT;
    unsigned char bytes[64];
    for (;;) {
        int active = 0;
        CURLMcode status = curl_multi_perform(mailbox->smtp_multi, &active);
        if (status != CURLM_OK)
            break;
        int remaining = 0;
        CURLMsg *message;
        int done = 0;
        while ((message = curl_multi_info_read(mailbox->smtp_multi, &remaining))) {
            if (message->msg == CURLMSG_DONE && message->easy_handle == mailbox->smtp) {
                result = message->data.result;
                done = 1;
            }
        }
        if (done)
            break;
        if (!still_running(mailbox) || (mailbox->warming && mailbox->warm_running &&
                                       !mailbox->warm_running(mailbox->warm_context))) {
            result = CURLE_ABORTED_BY_CALLBACK;
            break;
        }
        if (!active)
            break;
        struct curl_waitfd wake = {.fd = mailbox->wake[0], .events = CURL_WAIT_POLLIN};
        int events = 0;
        if (curl_multi_poll(mailbox->smtp_multi, &wake, 1, 1000, &events) != CURLM_OK)
            break;
        if (wake.revents & CURL_WAIT_POLLIN)
            while (read(mailbox->wake[0], bytes, sizeof bytes) > 0) { }
        /* Process any response before checking a simultaneous new-task hint.
           A completed NOOP keeps the authenticated connection ready to send. */
    }
    curl_multi_remove_handle(mailbox->smtp_multi, mailbox->smtp);
    return result;
}

int mailbox_warm_submit(Mailbox *mailbox, BridgeError *error)
{
    int64_t now = (int64_t)monotonic();
    if (now < mailbox->warm_at)
        return 0;
    mailbox->warm_at = now + 60;
    if (mailbox_ensure_token(mailbox, error))
        return -1;
    if (!still_running(mailbox) || (mailbox->warm_running && !mailbox->warm_running(mailbox->warm_context)))
        return 0;
    CURLU *url = smtp_url(mailbox);
    int rc = !url ? fail(error, "cannot prepare SMTP maintenance") : smtp_options(mailbox, url, error);
    if (!rc && (curl_easy_setopt(mailbox->smtp, CURLOPT_NOBODY, 1L) ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_CUSTOMREQUEST, "NOOP") ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_TIMEOUT_MS, 5000L)))
        rc = fail(error, "cannot prepare SMTP maintenance");
    mailbox->warming = 1;
    CURLcode status = rc ? CURLE_FAILED_INIT : smtp_perform(mailbox);
    mailbox->warming = 0;
    long response = 0;
    if (!rc)
        curl_easy_getinfo(mailbox->smtp, CURLINFO_RESPONSE_CODE, &response);
    if (mailbox->oauth && (status == CURLE_LOGIN_DENIED || response == 535))
        mailbox_oauth_invalidate(mailbox->oauth);
    if (!rc && (status != CURLE_OK || response != 250)) {
        if (status == CURLE_ABORTED_BY_CALLBACK && still_running(mailbox)) {
            mailbox->warm_at = (int64_t)monotonic() + 60;
        } else {
            mailbox->warm_delay = mailbox->warm_delay ? mailbox->warm_delay < 300 ? mailbox->warm_delay * 2 : 300 : 30;
            if (mailbox->warm_delay > 300)
                mailbox->warm_delay = 300;
            mailbox->warm_at = (int64_t)monotonic() + mailbox->warm_delay;
            rc = bridge_error(error, "SMTP", response, (int)status, "connection maintenance deferred");
        }
    } else if (!rc) {
        mailbox->warm_delay = 0;
        mailbox->warm_at = (int64_t)monotonic() + 60;
    }
    if (mailbox->smtp)
        curl_easy_reset(mailbox->smtp);
    curl_url_cleanup(url);
    return rc;
}

int mailbox_send_staged(Mailbox *mailbox, const char *task_id, const char *text,
                         const StagedFile *files, size_t count, char **sent_id, BridgeError *error)
{
    *sent_id = NULL;
    mailbox->sent_ms = 0;
    if (mailbox_ensure_token(mailbox, error)) {
        if (error)
            error->remote_code = BRIDGE_NOT_SUBMITTED;
        return -1;
    }
    Bytes identifier = {0};
    MailMime *message = mail_mime_open(mailbox->account, mailbox->dotmail, task_id, text, files, count, error);
    CURLU *url = smtp_url(mailbox);
    struct curl_slist *recipients = curl_slist_append(NULL, mailbox->dotmail);
    int rc = !message || !url || !recipients || mail_message_identifier(mailbox->account, task_id, &identifier);
    Upload upload = {.mailbox = mailbox, .message = message, .error = error};
    if (!rc)
        rc = smtp_options(mailbox, url, error);
    if (!rc && (mail_mime_length(message) > INT64_MAX ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_MAIL_FROM, mailbox->account) ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_MAIL_RCPT, recipients) ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_UPLOAD, 1L) ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_READFUNCTION, upload_mime) ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_READDATA, &upload) ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_SEEKFUNCTION, no_rewind) ||
                curl_easy_setopt(mailbox->smtp, CURLOPT_INFILESIZE_LARGE, (curl_off_t)mail_mime_length(message))))
        rc = fail(error, "cannot initialize SMTP upload");
    CURLcode status = CURLE_FAILED_INIT;
    long response = 0;
    if (!rc) {
        status = smtp_perform(mailbox);
        curl_easy_getinfo(mailbox->smtp, CURLINFO_RESPONSE_CODE, &response);
        if (mailbox->oauth && (status == CURLE_LOGIN_DENIED || response == 535))
            mailbox_oauth_invalidate(mailbox->oauth);
        if (status == CURLE_OK && response == 250 && upload.position == mail_mime_length(message)) {
            *sent_id = (char *)identifier.data;
            identifier = (Bytes){0};
            mailbox->sent_ms = (int64_t)time(NULL) * 1000;
            mailbox->warm_at = (int64_t)monotonic() + 60;
            mailbox->warm_delay = 0;
        } else {
            rc = upload.failed ? -1 : bridge_error(error, "SMTP", response,
                   !upload.position || response >= 400 ? BRIDGE_NOT_SUBMITTED : (int)status,
                   "mail submission did not complete");
        }
    } else if (error) {
        error->remote_code = BRIDGE_NOT_SUBMITTED;
        if (!error->reason)
            fail(error, "cannot prepare SMTP submission");
    }
    /* Keep the connection cache, release every borrowed upload pointer. */
    if (mailbox->smtp)
        curl_easy_reset(mailbox->smtp);
    curl_slist_free_all(recipients);
    curl_url_cleanup(url);
    mail_mime_close(message);
    bytes_clear(&identifier);
    return rc ? -1 : 0;
}

int mailbox_recover(Mailbox *mailbox, const char *task_id, char **sent_id, BridgeError *error)
{
    *sent_id = NULL;
    mailbox->sent_ms = 0;
    Bytes identifier = {0};
    int rc = mail_message_identifier(mailbox->account, task_id, &identifier);
    if (!rc)
        rc = connect_imap(mailbox, error) || select_folder(mailbox, mailbox->sent_folder, error);
    clist *matches = NULL;
    if (!rc)
        rc = search_mail(mailbox, 0, (const char *)identifier.data, &matches, error);
    for (clistiter *item = matches ? clist_begin(matches) : NULL; !rc && !*sent_id && item;
         item = clist_next(item)) {
        Metadata metadata = {0};
        rc = fetch_metadata(mailbox, *(uint32_t *)clist_content(item), &metadata, error);
        int invalid = 0;
        json_object *headers = !rc && metadata.found ? message_headers(&metadata.headers, &invalid) : NULL;
        if (!rc && metadata.found && !headers && !invalid)
            rc = fail(error, "cannot parse sent message headers");
        if (headers && mail_sent_headers_match(headers, mailbox->account, mailbox->dotmail,
                                                (const char *)identifier.data)) {
            *sent_id = strdup((const char *)identifier.data);
            if (!*sent_id)
                rc = fail(error, "cannot retain confirmed sent identifier");
            else
                mailbox->sent_ms = metadata.received_ms;
        }
        json_object_put(headers);
        bytes_clear(&metadata.headers);
    }
    if (matches)
        mailimap_search_result_free(matches);
    bytes_clear(&identifier);
    return rc ? -1 : 0;
}
