"""Transfer WeChat file messages through the iLink media CDN."""

import base64
import binascii
import hashlib
import secrets
from http.client import HTTPException
from urllib.error import HTTPError, URLError
from urllib.parse import quote, urlencode, urlsplit
from urllib.request import Request, build_opener

from cryptography.hazmat.primitives import padding
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

from common import RejectRedirects, ServiceError

CDN_BASE_URL = "https://novac2c.cdn.weixin.qq.com/c2c"
CDN_SERVICE = "微信 CDN"
CDN_TIMEOUT = 60
FILE_ITEM = 4
FILE_UPLOAD = 3


def is_file(item):
    return isinstance(item, dict) and item.get("type") == FILE_ITEM


def _filename(name):
    if not isinstance(name, str):
        return "attachment.bin"
    name = name.replace("\\", "/").rsplit("/", 1)[-1]
    name = name.replace("\x00", "").replace("\r", "").replace("\n", "")
    return name if name and name not in (".", "..") else "attachment.bin"


def _cdn_url(operation, full_url, parameter, *, file_key=None):
    if isinstance(full_url, str) and full_url.strip():
        url = full_url.strip()
        try:
            target = urlsplit(url)
            port = target.port
        except ValueError:
            raise ServiceError(CDN_SERVICE, code="invalid_media", detail="无效的文件传输地址。") from None
        host = target.hostname or ""
        if (
            target.scheme != "https"
            or target.username is not None
            or target.password is not None
            or port not in (None, 443)
            or not host.endswith((".weixin.qq.com", ".wechat.com"))
            or target.fragment
        ):
            raise ServiceError(CDN_SERVICE, code="invalid_media", detail="无效的文件传输地址。")
        return url

    if not isinstance(parameter, str) or not parameter:
        raise ServiceError(CDN_SERVICE, code="invalid_media", detail="缺少文件传输地址。")
    query = {"encrypted_query_param": parameter}
    if file_key is not None:
        query["filekey"] = file_key
    return f"{CDN_BASE_URL}/{operation}?{urlencode(query, quote_via=quote)}"


def _cdn_request(url, *, payload=None):
    headers = {"Accept-Encoding": "identity"}
    if payload is not None:
        headers["Content-Type"] = "application/octet-stream"
    try:
        request = Request(url, data=payload, headers=headers)
        # A signed file URL is handled by the CDN without the bot's authorization header.
        with build_opener(RejectRedirects()).open(request, timeout=CDN_TIMEOUT) as response:
            if response.status != 200:
                raise ServiceError(CDN_SERVICE, status=response.status)
            if payload is None:
                return response.read()
            parameter = response.headers.get("x-encrypted-param")
    except HTTPError as exc:
        exc.close()
        raise ServiceError(CDN_SERVICE, status=exc.code) from None
    except (URLError, OSError, HTTPException, ValueError) as exc:
        cause = exc.reason if isinstance(exc, URLError) else exc
        raise ServiceError(CDN_SERVICE, detail=type(cause).__name__) from None

    if not parameter:
        raise ServiceError(CDN_SERVICE, detail="CDN 上传响应缺少下载参数。")
    return parameter


def _decode_key(value):
    if isinstance(value, str):
        value = value.strip()
        try:
            key = base64.b64decode(value + "=" * (-len(value) % 4), altchars=b"-_", validate=True)
            if len(key) == 32:
                key = binascii.unhexlify(key)
            if len(key) == 16:
                return key
        except ValueError:
            pass
    raise ServiceError(CDN_SERVICE, code="invalid_media", detail="缺少有效的文件密钥。")


def _encrypt(plaintext, key):
    padder = padding.PKCS7(128).padder()
    encryptor = Cipher(algorithms.AES(key), modes.ECB()).encryptor()
    padded = padder.update(plaintext) + padder.finalize()
    return encryptor.update(padded) + encryptor.finalize()


def _decrypt(ciphertext, key):
    decryptor = Cipher(algorithms.AES(key), modes.ECB()).decryptor()
    unpadder = padding.PKCS7(128).unpadder()
    try:
        padded = decryptor.update(ciphertext) + decryptor.finalize()
        return unpadder.update(padded) + unpadder.finalize()
    except ValueError:
        raise ServiceError(CDN_SERVICE, code="invalid_media", detail="文件解密失败。") from None


def _md5(content):
    return hashlib.md5(content, usedforsecurity=False).hexdigest()


def download_file(item):
    file_item = item.get("file_item") if is_file(item) else None
    media = file_item.get("media") if isinstance(file_item, dict) else None
    if not isinstance(media, dict):
        raise ServiceError(CDN_SERVICE, code="invalid_media", detail="文件消息缺少附件信息。")

    key = _decode_key(media.get("aes_key"))
    url = _cdn_url("download", media.get("full_url"), media.get("encrypt_query_param"))
    content = _decrypt(_cdn_request(url), key)
    size = file_item.get("len")
    if size not in (None, "") and str(size) != str(len(content)):
        raise ServiceError(CDN_SERVICE, code="invalid_media", detail="文件长度校验失败。")
    checksum = file_item.get("md5")
    if isinstance(checksum, str) and checksum and checksum.casefold() != _md5(content):
        raise ServiceError(CDN_SERVICE, code="invalid_media", detail="文件摘要校验失败。")
    return _filename(file_item.get("file_name")), content


def prepare_file(wechat, filename, content):
    key = secrets.token_bytes(16)
    file_key = secrets.token_hex(16)
    ciphertext = _encrypt(content, key)
    signed = wechat.post("getuploadurl", {
        "filekey": file_key,
        "media_type": FILE_UPLOAD,
        "to_user_id": wechat.owner,
        "rawsize": len(content),
        "rawfilemd5": _md5(content),
        "filesize": len(ciphertext),
        "no_need_thumb": True,
        "aeskey": key.hex(),
    })
    url = _cdn_url("upload", signed.get("upload_full_url"), signed.get("upload_param"), file_key=file_key)
    parameter = _cdn_request(url, payload=ciphertext)
    return {
        "type": FILE_ITEM,
        "file_item": {
            "media": {
                "encrypt_query_param": parameter,
                "aes_key": base64.b64encode(key.hex().encode("ascii")).decode("ascii"),
                "encrypt_type": 1,
            },
            "file_name": _filename(filename),
            "len": str(len(content)),
        },
    }
