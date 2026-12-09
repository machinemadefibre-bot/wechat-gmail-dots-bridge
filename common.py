"""Small shared helpers for the bridge's HTTP clients and credentials."""

import json
import os
import re
import tempfile
from http.client import HTTPException
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.request import HTTPRedirectHandler, Request, build_opener


class BridgeError(Exception):
    """An operational error whose message is safe to log."""


class ServiceError(BridgeError):
    def __init__(self, service, *, status=None, code=None, detail=None):
        self.status = status
        self.code = code
        message = detail or "request failed"
        if status is not None:
            message = f"HTTP {status}"
        if code is not None:
            message = f"{message} ({code})"
        super().__init__(f"{service}: {message}")


class RejectRedirects(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        # A redirect must never forward a bearer token or an OAuth client secret.
        return None


def error_code(response):
    code = response.get("error")
    if isinstance(code, dict):
        errors = code.get("errors", [])
        code = errors[0].get("reason") if errors else code.get("status")
    if isinstance(code, str) and re.fullmatch(r"[A-Za-z0-9_]{1,64}", code):
        return code
    return None


def request_json(service, url, *, payload=None, form=None, body=None, headers=None, timeout=20):
    headers = {"Accept": "application/json", **(headers or {})}
    data = body
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    if form is not None:
        headers["Content-Type"] = "application/x-www-form-urlencoded"
        data = form.encode("ascii")

    request = Request(url, data=data, headers=headers)
    try:
        with build_opener(RejectRedirects()).open(request, timeout=timeout) as response:
            contents = response.read()
    except HTTPError as exc:
        code = None
        try:
            body = json.load(exc)
            if isinstance(body, dict):
                code = error_code(body)
        except (ValueError, OSError, HTTPException):
            pass
        finally:
            exc.close()
        raise ServiceError(service, status=exc.code, code=code) from None
    except (URLError, OSError, HTTPException) as exc:
        cause = exc.reason if isinstance(exc, URLError) else exc
        raise ServiceError(service, detail=type(cause).__name__) from None

    try:
        body = json.loads(contents)
    except (UnicodeError, ValueError):
        raise ServiceError(service, detail="invalid JSON response") from None
    if not isinstance(body, dict):
        raise ServiceError(service, detail="unexpected JSON response")
    return body


def read_json(path):
    try:
        result = json.loads(Path(path).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        raise BridgeError(f"无法读取配置文件 {Path(path).name}。") from None
    if not isinstance(result, dict):
        raise BridgeError(f"无法识别配置文件 {Path(path).name}。")
    return result


def write_private(path, data):
    path = Path(path)
    fd, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        Path(temporary).unlink(missing_ok=True)


def write_json(path, document):
    write_private(path, json.dumps(document, ensure_ascii=False).encode("utf-8"))


def strings(document, *keys):
    values = tuple(document.get(key) for key in keys)
    if any(not isinstance(value, str) or not value for value in values):
        raise BridgeError("授权配置缺少所需字段，请重新授权。")
    return values
