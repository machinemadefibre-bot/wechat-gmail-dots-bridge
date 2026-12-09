"""Command line for the WeChat and Dotmail bridge."""

import argparse
import os
import sys
from pathlib import Path

import gmail
import wechat
from common import BridgeError, read_json, strings


def main():
    parser = argparse.ArgumentParser(description="微信与 Dotmail 双向转发")
    parser.add_argument("--data-dir", type=Path, required=True)
    commands = parser.add_subparsers(dest="command", required=True)
    authorize = commands.add_parser("authorize-gmail", help="授权 Gmail 发送任务与读取回复")
    authorize.add_argument("--client", type=Path, required=True)
    authorize.add_argument("--addresses", type=Path)
    authorize.add_argument("--account")
    authorize.add_argument("--dotmail")
    authorize.add_argument("--port", type=int, default=8765)
    login = commands.add_parser("login-wechat", help="生成微信绑定二维码")
    login.add_argument("--qr", type=Path)
    commands.add_parser("run", help="启动转发")
    args = parser.parse_args()
    data = args.data_dir

    os.umask(0o077)
    data.mkdir(parents=True, exist_ok=True)
    if args.command == "authorize-gmail":
        if args.addresses:
            account, dotmail = strings(read_json(args.addresses), "account", "dotmail")
        else:
            if not args.account or not args.dotmail:
                authorize.error("请提供 --addresses，或同时提供 --account 和 --dotmail。")
            account, dotmail = args.account, args.dotmail
        gmail.authorize(data / "gmail.json", args.client, account, dotmail, args.port)
    elif args.command == "login-wechat":
        wechat.login(data / "wechat.json", args.qr or data / "wechat.png")
    else:
        from runtime import run

        run(data)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (BridgeError, OSError) as exc:
        print(exc, file=sys.stderr)
        sys.exit(1)
