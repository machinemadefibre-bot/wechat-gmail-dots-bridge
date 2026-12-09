"""Gmail API transport, MIME processing, and installed-app authorization."""

import base64
import hashlib
import mimetypes
import re
import secrets
import time
from email import policy
from email.headerregistry import Address
from email.message import EmailMessage
from email.parser import BytesParser
from email.utils import formatdate, getaddresses
from html.parser import HTMLParser
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import parse_qs, quote, urlencode, urlsplit

from common import BridgeError, ServiceError, read_json, request_json, strings, write_json

API = "https://gmail.googleapis.com/gmail/v1/users/me"
UPLOAD = "https://gmail.googleapis.com/upload/gmail/v1/users/me"
AUTH = "https://accounts.google.com/o/oauth2/v2/auth"
TOKEN = "https://oauth2.googleapis.com/token"
SCOPES = {
    "https://www.googleapis.com/auth/gmail.readonly",
    "https://www.googleapis.com/auth/gmail.send",
}
REPLY_HEADERS = (
    "From", "To", "Delivered-To", "Message-ID", "Authentication-Results",
)
GOOGLE_AUTH = re.compile(r"^\s*mx\.google\.com(?:\s+\d+)?\s*;", re.IGNORECASE)
AUTH_METHOD = re.compile(r"^\s*(dmarc|dkim)\s*=\s*([a-z]+)\b", re.IGNORECASE)
AUTH_PROPERTY = re.compile(r'\bheader\.(from|d|i)\s*=\s*(?:"([^"]+)"|([^\s;]+))', re.IGNORECASE)
DOTMAIL_FOOTER = re.compile(
    r"由 ChatGPT 中的个人助理 dot 发送。"
    r"|Sent by (?:dot,? (?:your|the) personal assistant in ChatGPT"
    r"|(?:your|the) personal assistant dot in ChatGPT)\.",
    re.IGNORECASE,
)
QUOTE_MAILBOX = r"[^<>@\s]+@[^<>@\s]+"
GMAIL_QUOTE_HEADER = re.compile(
    rf"On .+,(?:.*<{QUOTE_MAILBOX}>| {QUOTE_MAILBOX}) wrote:", re.IGNORECASE,
)


def base64url(data):
    return base64.urlsafe_b64encode(data).decode("ascii").rstrip("=")


def mailbox(value):
    try:
        value = Address(addr_spec=value.strip())
        if value.username and value.domain:
            return value.addr_spec
    except (TypeError, ValueError):
        pass
    raise BridgeError("邮箱地址格式无效。")


def same_mailbox(first, second):
    return first.casefold() == second.casefold()


def exchange(data):
    return request_json("Google OAuth", TOKEN, form=urlencode(data))


def gmail_headers(message):
    headers = {}
    for header in message.get("payload", {}).get("headers", []):
        headers.setdefault(header["name"].casefold(), []).append(header["value"])
    return headers


def header_addresses(headers, name):
    return [email for _, email in getaddresses(headers.get(name, [])) if email]


def is_dot_reply(headers, dotmail, account):
    senders = header_addresses(headers, "from")
    if len(senders) != 1 or not same_mailbox(dotmail, senders[0]):
        return False
    delivery = headers.get("delivered-to", [])
    recipients = (
        header_addresses({"delivered-to": delivery[:1]}, "delivered-to")
        if delivery else header_addresses(headers, "to")
    )
    if not any(same_mailbox(account, address) for address in recipients):
        return False

    # RFC 8601 places the receiving service's result before upstream results.
    google = next((value for value in headers.get("authentication-results", [])
                   if GOOGLE_AUTH.match(value)), "")
    domain = dotmail.rpartition("@")[2].casefold()
    dmarc = dkim = False
    for item in google.split(";")[1:]:
        item = re.sub(r"\([^()]*\)", "", item)
        method = AUTH_METHOD.match(item)
        if not method:
            continue
        protocol, result = method[1].casefold(), method[2].casefold()
        properties = {key.casefold(): (quoted or bare).casefold()
                      for key, quoted, bare in AUTH_PROPERTY.findall(item)}
        if protocol == "dmarc":
            if result == "fail":
                return False
            dmarc |= result == "pass" and properties.get("from") == domain
        else:
            signature_domain = properties.get("d") or properties.get("i", "").rpartition("@")[2]
            dkim |= result == "pass" and signature_domain == domain
    return dmarc or dkim


class Gmail:
    def __init__(self, config):
        self.client_id, self.client_secret, self.refresh_token, self.account, self.dotmail = strings(
            config, "client_id", "client_secret", "refresh_token", "account", "dotmail",
        )
        self.access_token = ""
        self.access_deadline = 0

    def token(self):
        if time.monotonic() >= self.access_deadline:
            grant = exchange({
                "client_id": self.client_id,
                "client_secret": self.client_secret,
                "refresh_token": self.refresh_token,
                "grant_type": "refresh_token",
            })
            self.access_token, = strings(grant, "access_token")
            self.access_deadline = time.monotonic() + max(0, grant.get("expires_in", 3600) - 45)
        return self.access_token

    def api(self, endpoint, *, params=None, payload=None, access=None, upload=None):
        query = f"?{urlencode(params, doseq=True)}" if params else ""
        try:
            headers = {"Authorization": f"Bearer {access or self.token()}"}
            if upload is not None:
                headers["Content-Type"] = "message/rfc822"
            return request_json(
                "Gmail", f"{UPLOAD if upload is not None else API}/{endpoint}{query}",
                headers=headers, payload=payload, body=upload, timeout=60 if upload is not None else 20,
            )
        except ServiceError as exc:
            if exc.status == 401:
                self.access_deadline = 0
            raise

    def check_account(self):
        profile, = strings(self.api("profile"), "emailAddress")
        if not same_mailbox(profile, self.account):
            raise BridgeError("Google 授权使用的邮箱与你指定的发件邮箱不符。")

    def message_id(self, task_id):
        return f"<{task_id}@{self.account.rpartition('@')[2]}>"

    def send(self, task_id, text, access, attachments=()):
        message = EmailMessage(policy=policy.SMTP)
        message["From"] = self.account
        message["To"] = self.dotmail
        message["Subject"] = "微信任务"
        message["Date"] = formatdate()
        message["Message-ID"] = self.message_id(task_id)
        message.set_content(text)
        for filename, content in attachments:
            mime, encoding = mimetypes.guess_type(filename)
            if mime is None or encoding or mime.startswith(("message/", "multipart/")):
                mime = "application/octet-stream"
            maintype, subtype = mime.split("/", 1)
            message.add_attachment(content, maintype=maintype, subtype=subtype, filename=filename)
        if attachments:
            return self.api(
                "messages/send", params={"uploadType": "media"}, upload=message.as_bytes(), access=access,
            )
        return self.api("messages/send", payload={"raw": base64url(message.as_bytes())}, access=access)

    def list_messages(self, query, *, labels=()):
        params = {"q": query, "labelIds": labels}
        while True:
            page = self.api("messages", params=params)
            yield from page.get("messages", [])
            page_token = page.get("nextPageToken")
            if not page_token:
                return
            params["pageToken"] = page_token

    def recover_sent(self, task_id):
        identifier = self.message_id(task_id)
        for entry in self.list_messages(f"rfc822msgid:{identifier}", labels=("SENT",)):
            message = self.metadata(entry["id"])
            if message is None:
                continue
            headers = gmail_headers(message)
            if (
                identifier in headers.get("message-id", ())
                and any(same_mailbox(address, self.account) for address in header_addresses(headers, "from"))
                and any(same_mailbox(address, self.dotmail) for address in header_addresses(headers, "to"))
            ):
                return message
        return None

    def metadata(self, message_id):
        return self.message(message_id, {
            "format": "metadata", "metadataHeaders": REPLY_HEADERS,
        })

    def message(self, message_id, params):
        try:
            return self.api(f"messages/{quote(message_id, safe='')}", params=params)
        except ServiceError as exc:
            if exc.status == 404:
                return None
            raise

    def read_reply(self, message_id):
        result = self.message(message_id, {"format": "raw"})
        if result is None:
            return None
        raw, = strings(result, "raw")
        decoded = base64.urlsafe_b64decode(raw + "=" * (-len(raw) % 4))
        message = BytesParser(policy=policy.default).parsebytes(decoded)
        return mime_text(message), tuple(mime_files(message))


def mime_text(message):
    body = message.get_body(preferencelist=("plain", "html"))
    if body is None or body.get_filename():
        return ""
    content = body.get_payload(decode=True) or b""
    try:
        text = content.decode(body.get_content_charset() or "utf-8", errors="replace")
    except LookupError:
        text = content.decode("utf-8", errors="replace")
    has_gmail_quote = False
    if body.get_content_type() == "text/html":
        parser = HtmlText()
        parser.feed(text)
        parser.close()
        text = "".join(parser.parts).strip("\r\n")
        has_gmail_quote = parser.has_gmail_quote
    text = strip_dotmail_footer(text, has_gmail_quote)
    return text if text.strip() else ""


def strip_dotmail_footer(text, has_gmail_quote):
    lines = text.splitlines(keepends=True)
    for marker in range(len(lines) - 1, -1, -1):
        if not DOTMAIL_FOOTER.fullmatch(" ".join(lines[marker].split())):
            continue

        tail = [line.strip() for line in lines[marker + 1:] if line.strip()]
        header_end = next((index for index, line in enumerate(tail) if line.startswith(">")), len(tail))
        if tail and (
            not GMAIL_QUOTE_HEADER.fullmatch(" ".join(tail[:header_end]))
            or any(not line.startswith(">") for line in tail[header_end:])
        ):
            continue

        divider = marker - 1
        while divider >= 0 and not lines[divider].strip():
            divider -= 1
        if has_gmail_quote:
            cut = marker
        elif divider >= 0 and lines[divider].strip() == "---":
            cut = divider
        else:
            continue
        # Remove the blank separator line introduced by the footer, retaining the reply's formatting.
        if cut and not lines[cut - 1].strip():
            cut -= 1
        return "".join(lines[:cut])
    return text


def mime_files(part):
    filename = part.get_filename()
    if filename or part.is_attachment():
        content = part.get_payload(decode=True)
        if content is None and part.is_multipart():
            if part.get_content_type() == "message/rfc822":
                content = part.get_payload(0).as_bytes(policy=policy.SMTP)
            else:
                content = part.as_bytes(policy=policy.SMTP)
        extension = mimetypes.guess_extension(part.get_content_type()) or ""
        yield filename or f"attachment{extension}", content or b""
    elif part.is_multipart() and part.get_content_maintype() == "multipart":
        for child in part.iter_parts():
            yield from mime_files(child)


class HtmlText(HTMLParser):
    newlines = {
        "br", "div", "p", "ul", "ol", "li", "tr", "blockquote",
        "h1", "h2", "h3", "h4", "h5", "h6", "pre",
    }
    hidden = {"head", "style", "script", "template"}
    quote_classes = {"gmail_quote_container", "gmail_quote", "gmail_attr"}
    void_tags = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link",
                 "meta", "param", "source", "track", "wbr"}

    def __init__(self):
        super().__init__()
        self.parts = []
        self.skipping = []
        self.has_gmail_quote = False

    def handle_starttag(self, tag, attrs):
        if self.skipping:
            if tag not in self.void_tags:
                self.skipping.append(tag)
            return
        classes = (dict(attrs).get("class") or "").split()
        if self.quote_classes.intersection(classes):
            self.has_gmail_quote = True
            if tag not in self.void_tags:
                self.skipping.append(tag)
            return
        if tag in self.hidden:
            self.skipping.append(tag)
        elif tag == "hr":
            self.parts.append("\n---\n")
        elif tag in self.newlines:
            self.parts.append("\n")

    def handle_endtag(self, tag):
        if self.skipping:
            if tag == self.skipping[-1]:
                self.skipping.pop()
            return
        if tag in self.newlines and tag != "br":
            self.parts.append("\n")
        if tag in ("td", "th"):
            self.parts.append(" ")

    def handle_data(self, data):
        if not self.skipping:
            self.parts.append(data)


def authorization_code(client_id, port, challenge):
    state = secrets.token_urlsafe(32)
    result = {}

    class Callback(BaseHTTPRequestHandler):
        def setup(self):
            self.request.settimeout(10)
            super().setup()

        def log_message(self, *_args):
            pass

        def do_GET(self):
            url = urlsplit(self.path)
            values = parse_qs(url.query)
            returned = values.get("state", [""])[0]
            if url.path != "/oauth/callback" or not secrets.compare_digest(
                returned.encode("utf-8"), state.encode("ascii"),
            ):
                self.send_error(404)
                return

            result.update(values)
            body = "已收到 Google 授权结果，可以返回部署窗口。".encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Referrer-Policy", "no-referrer")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    with HTTPServer(("127.0.0.1", port), Callback) as server:
        redirect = f"http://127.0.0.1:{server.server_port}/oauth/callback"
        parameters = urlencode({
            "client_id": client_id,
            "redirect_uri": redirect,
            "response_type": "code",
            "scope": " ".join(sorted(SCOPES)),
            "access_type": "offline",
            "prompt": "consent",
            "state": state,
            "code_challenge": challenge,
            "code_challenge_method": "S256",
        })
        print("请在浏览器打开下列链接并授权指定的 Google 账号。", flush=True)
        print(f"{AUTH}?{parameters}", flush=True)
        server.timeout = 1
        deadline = time.monotonic() + 600
        while not result and time.monotonic() < deadline:
            server.handle_request()
    code = result.get("code", [""])[0]
    if not code:
        raise BridgeError("Google 授权未完成，请重新开始。")
    return code, redirect


def authorize(path, client_path, account, dotmail, port):
    if not client_path:
        raise BridgeError("请指定下载的 Google 桌面应用 OAuth JSON。")
    account, dotmail = mailbox(account), mailbox(dotmail)
    client = read_json(client_path).get("installed")
    if not isinstance(client, dict):
        raise BridgeError("Google OAuth JSON 必须来自桌面应用类型。")
    client_id, client_secret = strings(client, "client_id", "client_secret")
    verifier = secrets.token_urlsafe(64)
    challenge = base64url(hashlib.sha256(verifier.encode("ascii")).digest())
    code, redirect = authorization_code(client_id, port, challenge)
    grant = exchange({
        "client_id": client_id,
        "client_secret": client_secret,
        "code": code,
        "code_verifier": verifier,
        "redirect_uri": redirect,
        "grant_type": "authorization_code",
    })
    refresh_token, access_token = strings(grant, "refresh_token", "access_token")
    if "scope" in grant and not SCOPES.issubset(grant["scope"].split()):
        raise BridgeError("Google 授权未包含 Gmail 发信和读信所需权限。")
    config = {
        "client_id": client_id,
        "client_secret": client_secret,
        "refresh_token": refresh_token,
        "account": account,
        "dotmail": dotmail,
    }
    gmail = Gmail(config)
    gmail.access_token = access_token
    gmail.access_deadline = time.monotonic() + grant.get("expires_in", 3600)
    gmail.check_account()
    write_json(path, config)
    print("Gmail 授权完成。", flush=True)
