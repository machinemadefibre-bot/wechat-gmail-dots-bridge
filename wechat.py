"""Text transport for the Tencent Weixin iLink Bot protocol."""

import base64
import getpass
import io
import secrets
import time
from urllib.parse import urlencode, urlsplit

from common import BridgeError, ServiceError, read_json, request_json, strings, write_json, write_private

BASE_URL = "https://ilinkai.weixin.qq.com"
PROTOCOL_VERSION = "3.0.0-beta-1"
APP_VERSION = str(3 << 16)
SERVICE = "微信 iLink"
REPLY_WINDOW = 24 * 60 * 60
TEXT_BYTES = 1800


def api_origin(value):
    url = urlsplit(value)
    host = url.hostname or ""
    if (
        url.scheme != "https"
        or url.netloc != host
        or not host.endswith((".weixin.qq.com", ".wechat.com"))
        or url.path not in ("", "/")
        or url.query
        or url.fragment
    ):
        raise BridgeError("微信返回了无效的服务地址。")
    return f"https://{host}"


def call(origin, endpoint, *, payload=None, query=None, token=None, timeout=15):
    headers = {"iLink-App-Id": "bot", "iLink-App-ClientVersion": APP_VERSION}
    if payload is not None:
        uin = str(secrets.randbits(32)).encode("ascii")
        headers.update({
            "AuthorizationType": "ilink_bot_token",
            "X-WECHAT-UIN": base64.b64encode(uin).decode("ascii"),
        })
    if token:
        headers["Authorization"] = f"Bearer {token}"
        payload = {
            **payload,
            "base_info": {
                "channel_version": PROTOCOL_VERSION,
                "bot_agent": "WeChatDotsBridge/1.0",
            },
        }
    suffix = f"?{urlencode(query)}" if query else ""
    response = request_json(
        SERVICE, f"{origin}/ilink/bot/{endpoint}{suffix}",
        headers=headers, payload=payload, timeout=timeout,
    )
    codes = [response.get(key) for key in ("ret", "errcode")]
    failures = [code for code in codes if isinstance(code, int) and code]
    if failures:
        raise ServiceError(SERVICE, code=-14 if -14 in failures else failures[0])
    return response


class WeChat:
    def __init__(self, path):
        config = read_json(path)
        self.token, self.bot_id, self.owner, origin = strings(
            config, "bot_token", "bot_id", "owner", "base_url",
        )
        self.origin = api_origin(origin)
        self.poll_timeout = 35

    def post(self, endpoint, payload, timeout=15):
        return call(self.origin, endpoint, payload=payload, token=self.token, timeout=timeout)

    def poll(self, cursor):
        result = self.post("getupdates", {"get_updates_buf": cursor}, self.poll_timeout + 5)
        duration = result.get("longpolling_timeout_ms")
        if isinstance(duration, int) and duration > 0:
            self.poll_timeout = duration / 1000
        return result

    def send(self, token, client_id, text):
        self.send_item(token, client_id, {"type": 1, "text_item": {"text": text}})

    def send_item(self, token, client_id, item):
        self.post("sendmessage", {
            "msg": {
                "from_user_id": "",
                "to_user_id": self.owner,
                "client_id": client_id,
                "message_type": 2,
                "message_state": 2,
                "context_token": token,
                "item_list": [item],
            },
        })


def chunks(text):
    raw = text.encode("utf-8")
    offset = 0
    while offset < len(raw):
        end = min(offset + TEXT_BYTES, len(raw))
        if end < len(raw):
            while raw[end] & 0xC0 == 0x80:
                end -= 1
            line = raw.rfind(b"\n", offset + (end - offset) // 2, end)
            if line >= 0:
                end = line + 1
        yield raw[offset:end].decode("utf-8")
        offset = end


def write_qr(path, content, qrcode):
    png = io.BytesIO()
    qrcode.make(content).save(png)
    write_private(path, png.getvalue())
    print(f"请用微信扫描二维码并确认连接。二维码文件 {path}", flush=True)


def login(path, qr_path):
    try:
        import qrcode
    except ImportError:
        raise BridgeError('生成二维码需要安装 qrcode[pil]==8.2。') from None

    qr_path.parent.mkdir(parents=True, exist_ok=True)
    expires = time.monotonic() + 480
    for _ in range(3):
        result = call(BASE_URL, "get_bot_qrcode", payload={"local_token_list": []},
                      query={"bot_type": 3})
        qr_id, content = strings(result, "qrcode", "qrcode_img_content")
        write_qr(qr_path, content, qrcode)
        origin = BASE_URL
        pin = ""
        while time.monotonic() < expires:
            query = {"qrcode": qr_id}
            if pin:
                query["verify_code"] = pin
            try:
                result = call(origin, "get_qrcode_status", query=query, timeout=35)
            except ServiceError as exc:
                if exc.status is not None and 400 <= exc.status < 500:
                    raise
                time.sleep(1)
                continue
            status = result.get("status", "wait")
            if "need_verifycode" in status:
                pin = getpass.getpass("请输入微信显示的配对数字。").strip()
            elif status == "scaned":
                pin = ""
            elif status == "scaned_but_redirect" and result.get("redirect_host"):
                origin = api_origin(f"https://{result['redirect_host']}")
            elif status == "confirmed":
                token, bot_id, owner = strings(result, "bot_token", "ilink_bot_id", "ilink_user_id")
                write_json(path, {
                    "bot_token": token,
                    "bot_id": bot_id,
                    "owner": owner,
                    "base_url": api_origin(result.get("baseurl") or origin),
                })
                print("微信绑定成功。", flush=True)
                return
            elif status == "binded_redirect":
                if path.is_file():
                    print("微信已绑定。", flush=True)
                    return
                raise BridgeError("微信返回已绑定。请在微信检查现有的 ClawBot 连接。")
            elif status in ("expired", "verify_code_blocked"):
                break
            time.sleep(1)
        if time.monotonic() >= expires:
            break
    raise BridgeError("微信扫码授权已过期，请重新开始。")
