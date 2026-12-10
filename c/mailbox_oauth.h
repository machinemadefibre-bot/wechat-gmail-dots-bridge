#ifndef WECHAT_DOTS_MAILBOX_OAUTH_H
#define WECHAT_DOTS_MAILBOX_OAUTH_H

#include "bridge.h"

typedef struct MailboxOAuth MailboxOAuth;

MailboxOAuth *mailbox_oauth_open(json_object *config, const char *credential_identity,
                                  BridgeError *error);
void mailbox_oauth_close(MailboxOAuth *oauth);
void mailbox_oauth_use_tls_cache(MailboxOAuth *oauth, CURLSH *cache);
int mailbox_oauth_ensure(MailboxOAuth *oauth, BridgeError *error);
const char *mailbox_oauth_token(const MailboxOAuth *oauth);
int64_t mailbox_oauth_refresh_at(const MailboxOAuth *oauth);
double mailbox_oauth_retry_at(const MailboxOAuth *oauth);
void mailbox_oauth_invalidate(MailboxOAuth *oauth);

#endif
