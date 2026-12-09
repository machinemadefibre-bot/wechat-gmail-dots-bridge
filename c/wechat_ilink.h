#ifndef WECHAT_ILINK_H
#define WECHAT_ILINK_H

#include <json-c/json.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    uint8_t *fixed;
} Bytes;

typedef struct {
    const char *service;
    long http_status;
    int remote_code;
    const char *reason;
} BridgeError;

typedef struct {
    char *name;
    char *id;
    Bytes content;
    size_t size;
    int size_known;
    int transfer_encoding;
} Attachment;

/* Zero-initialize owned outputs. Error strings are borrowed and need no release. */
void bytes_clear(Bytes *bytes);
void bytes_use_fixed(Bytes *bytes, void *buffer, size_t capacity);
void attachment_clear(Attachment *attachment);

typedef struct WeChat WeChat;
WeChat *wechat_open(json_object *config, BridgeError *error);
void wechat_close(WeChat *wechat);
const char *wechat_owner(const WeChat *wechat);
const char *wechat_bot_id(const WeChat *wechat);
const char *wechat_token(const WeChat *wechat);
int wechat_notify(WeChat *wechat, BridgeError *error);
int wechat_poll(WeChat *wechat, const char *cursor, json_object **result, BridgeError *error);
int wechat_send_text(WeChat *wechat, const char *context_token, const char *client_id,
                     const char *text, BridgeError *error);
int wechat_send_item(WeChat *wechat, const char *context_token, const char *client_id,
                     json_object *item, BridgeError *error);
int wechat_download_file(WeChat *wechat, json_object *descriptor, Attachment *file,
                         BridgeError *error);
int wechat_prepare_file(WeChat *wechat, const char *filename, const Bytes *content,
                        json_object **item, BridgeError *error);

typedef int (*WeChatRead)(void *context, size_t offset, void *data, size_t capacity,
                          size_t *count, BridgeError *error);
typedef int (*WeChatWrite)(void *context, const uint8_t *data, size_t count, BridgeError *error);

/* The caller frees name. SIZE_MAX means the descriptor did not contain a plaintext size. */
int wechat_file_info(const json_object *descriptor, char **name, size_t *expected, BridgeError *error);
/* The sink receives candidates until final padding, length and any advertised MD5 are verified. */
int wechat_download_stream(WeChat *wechat, const json_object *descriptor, WeChatWrite sink,
                            void *context, BridgeError *error);
/* Source stays readable and immutable through upload. Digest is its 16-byte plaintext MD5. */
int wechat_prepare_stream(WeChat *wechat, const char *filename, size_t size,
                           const uint8_t digest[16], WeChatRead source, void *context,
                           json_object **item, BridgeError *error);

typedef struct WeChatLogin WeChatLogin;
WeChatLogin *wechat_login_open(BridgeError *error);
void wechat_login_close(WeChatLogin *login);
int wechat_login_get_qr(WeChatLogin *login, json_object **result, BridgeError *error);
int wechat_login_poll(WeChatLogin *login, const char *qr_id, const char *pin,
                      json_object **result, BridgeError *error);
int wechat_login_config(const WeChatLogin *login, const json_object *binding,
                        json_object **config, BridgeError *error);

#ifdef __cplusplus
}
#endif
#endif
