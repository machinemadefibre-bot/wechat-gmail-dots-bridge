#ifndef WECHAT_DOTS_MAILBOX_H
#define WECHAT_DOTS_MAILBOX_H

#include "bridge.h"

typedef struct Mailbox Mailbox;
typedef int (*MailboxSubmit)(void *context, BridgeError *error);
typedef int (*MailboxAccept)(void *context, const char *source_id,
                              const char *stable_key, int64_t received_ms,
                              BridgeError *error);
typedef int (*MailboxRunning)(void *context);
typedef void (*MailboxNotice)(void *context);

/* Each handle is owned by one worker. Config strings are copied. */
Mailbox *mailbox_open(json_object *config, BridgeError *error);
void mailbox_close(Mailbox *mailbox);
const char *mailbox_account(const Mailbox *mailbox);
const char *mailbox_dotmail(const Mailbox *mailbox);
const char *mailbox_identity(const Mailbox *mailbox);
void mailbox_use_tls_cache(Mailbox *mailbox, CURLSH *cache);
void mailbox_use_spool_pool(Mailbox *mailbox, SpoolPool *pool);
void mailbox_before_submit(Mailbox *mailbox, MailboxSubmit callback, void *context);
void mailbox_while_running(Mailbox *mailbox, MailboxRunning callback, void *context);
void mailbox_while_warming(Mailbox *mailbox, MailboxRunning callback, void *context);
/* Called by the owning listener to wake an independent collector. May run again
   when another arrival is observed while completing the same IDLE command. */
void mailbox_on_notice(Mailbox *mailbox, MailboxNotice callback, void *context);
void mailbox_wake(Mailbox *mailbox);
int mailbox_warm_submit(Mailbox *mailbox, BridgeError *error);
int mailbox_check(Mailbox *mailbox, BridgeError *error);
int mailbox_ensure_token(Mailbox *mailbox, BridgeError *error);
int64_t mailbox_refresh_at(const Mailbox *mailbox);
double mailbox_retry_at(const Mailbox *mailbox);
int64_t mailbox_sent_ms(const Mailbox *mailbox);
int mailbox_send_staged(Mailbox *mailbox, const char *task_id, const char *text,
                         const StagedFile *files, size_t count, char **sent_id,
                         BridgeError *error);
/* A missing sent copy is inconclusive. Never automatically replay UNKNOWN SMTP DATA. */
int mailbox_recover(Mailbox *mailbox, const char *task_id, char **sent_id,
                     BridgeError *error);
/* The caller frees next_cursor and commits it only after every accept callback succeeds.
   Callbacks receive authenticated mail only. Stable keys hash the complete original mail.
   Source IDs retain UIDVALIDITY, UID and content hash and can reopen retained originals. */
int mailbox_scan(Mailbox *mailbox, const char *saved_cursor, int64_t start_ms,
                  MailboxAccept accept, void *context, char **next_cursor,
                  BridgeError *error);
int mailbox_read_reply(Mailbox *mailbox, const char *source_id, Reply *reply,
                        BridgeError *error);
int mailbox_fetch_staged(Mailbox *mailbox, const char *source_id,
                          const Attachment *file, Spool *destination, BridgeError *error);
/* Add this original-message spool key to the existing durable cleanup queue when the
   final outgoing item for source_id succeeds. The output buffer is at least 97 bytes. */
int mailbox_source_key(const char *source_id, char key[97]);
/* Waits for IDLE notification, interruption or timeout. Unsupported IDLE returns 1.
   interrupt is safe from a different thread and wakes an active IDLE wait. */
int mailbox_idle(Mailbox *mailbox, double seconds, BridgeError *error);
void mailbox_interrupt(Mailbox *mailbox);

/* MIME implementations shared with the Gmail backend. */
typedef struct MailMime MailMime;
MailMime *mail_mime_open(const char *account, const char *recipient,
                         const char *task_id, const char *text,
                         const StagedFile *files, size_t count, BridgeError *error);
size_t mail_mime_length(const MailMime *message);
int mail_mime_read(void *message, size_t offset, void *output, size_t capacity,
                    size_t *count, BridgeError *error);
void mail_mime_close(MailMime *message);
int mail_message_identifier(const char *account, const char *task_id, Bytes *identifier);
int mail_headers_authenticated(json_object *headers, const char *account,
                                 const char *sender, const char *authserv_id);
int mail_sent_headers_match(json_object *headers, const char *account,
                              const char *recipient, const char *identifier);
int mail_parse_original(Spool *source, Reply *reply, BridgeError *error);
int mail_decode_attachment(const Attachment *file, Spool *destination,
                             BridgeError *error);

#endif
