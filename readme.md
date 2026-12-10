# wechat-dots-bridge

v2.0.0 使用 C，支持 Gmail Pub/Sub 和按配额调速。[C 版构建、依赖和部署说明](c/README.md)。

同一 WSL 环境限制为 2 个逻辑 CPU，每项测 3 轮取中位数。附件测试每个方向各传 8 MiB，桥进程峰值内存从 Python v1.0.1 的 161.20 MiB 降至 v2.0.0 的 18.55 MiB（约 88.5%）。空闲时从模拟 Gmail 注入来信到模拟微信收到正文的时间由 12.919 秒降至 7.83 毫秒。[测试条件与完整对照](https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge/releases/tag/v2.0.0)。

Python 版可继续使用。[Python v1.0.1](https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge/releases/tag/v1.0.1)。

在个人微信 ClawBot 发文字或文件，由已授权的 Gmail 发给 Dots。同一条微信消息里的文件作为邮件附件。微信只收到 Dots 的原文和附件。

## Python 版启动

准备 Python 3.10 或更新版本。用能给 Dots 发任务的 Google 账号启用 Gmail API，并下载 [Personal mode 桌面应用的 OAuth 客户端 JSON](https://support.google.com/cloud/answer/15544987#quick_setup_for_personal_use)。使用不同目录存放程序和授权数据。把示例中的两个邮箱替换成你的 Gmail 地址和 Dots 提供的 Dotmail 地址。

```sh
python -m pip install cryptography 'qrcode[pil]==8.2'
python bridge.py --data-dir ./private authorize-gmail --client ./client.json --account gmail-address@example.com --dotmail dotmail-address@example.com
python bridge.py --data-dir ./private login-wechat --qr ./private/wechat.png
python bridge.py --data-dir ./private run
```

打开 Gmail 授权链接，并使用自己的微信扫码。Gmail 授权回调在本机 `127.0.0.1:8765`，需要 `gmail.send` 和 `gmail.readonly`。也可在本机授权后，把数据目录内的 `gmail.json` 和 `wechat.json` 通过 SSH 交给服务器服务账号。扫码完成后可以移除二维码。

## Python 版在 Linux 上常驻

授权完成后，从项目目录安装 systemd 服务。系统 Python 需能导入 `cryptography`，Debian 和 Ubuntu 可用 `python3-cryptography`。 [腾讯微信 iLink 协议](https://github.com/Tencent/openclaw-weixin/blob/main/docs/protocol.md)

```sh
sudo useradd --system --user-group --shell /usr/sbin/nologin wechat-dots-bridge
sudo install -d /opt/wechat-dots-bridge
sudo install -m 0644 ./*.py /opt/wechat-dots-bridge/
sudo install -d -m 0700 -o wechat-dots-bridge -g wechat-dots-bridge /var/lib/wechat-dots-bridge
sudo install -m 0600 -o wechat-dots-bridge -g wechat-dots-bridge ./private/gmail.json ./private/wechat.json /var/lib/wechat-dots-bridge/
sudo install -m 0644 deploy/wechat-dots-bridge.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now wechat-dots-bridge.service
sudo systemctl status wechat-dots-bridge.service
```

微信的回复窗口是你最后一次发消息后的 24 小时。之后发「查结果」可接收等待转发的回复。微信重试沿用同一个客户端消息 ID，连接在回执前中断时可能重复显示。Gmail 未确认提交时会检查发件箱。故障记录在 `/var/log/wechat-dots-bridge/bridge.log`。 [腾讯回复窗口说明](https://github.com/Tencent/openclaw-weixin/issues/185)

附件只在内存处理。等待重试时，服务器保留来源和投递信息，按需从微信或 Gmail 重新读取原件。
