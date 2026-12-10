# WeChat Dots Bridge

通过微信向 Dots 发送文字和文件，并接收 Dots 经 Gmail 返回的正文和附件。v2.0 使用 C 常驻进程，支持 Gmail Pub/Sub 通知和腾讯微信 iLink 协议。

## 功能

- 将绑定微信账号的私聊消息转发到指定的 Dotmail 邮箱，文件作为邮件附件发送。
- 将 Dots 的回复和附件发回微信，去掉邮件中的模板署名和历史引用。
- 收信时核验发件人、收件人及 Google 的邮件认证结果，排除垃圾邮件、回收站和已发送邮件。
- 收到 Gmail 推送后立即同步。平时每秒补查一次，Gmail 确认发信后最多两分钟内每 100 毫秒补查一次，收到有效回复后恢复平时的间隔。实际频率受网络、服务响应和配额影响。
- 已知大小的小文件优先使用内存缓冲，较大或未知大小的文件暂存到磁盘。失败的暂存文件可用于重试，转发成功或确认源文件不可获取后清理。
- 发送状态和待投递消息保存在 SQLite 数据库中，进程重启后继续处理。

## 准备授权

在自己的电脑上准备可向 Dots 发任务的 Gmail 账号和 Dotmail 地址。在同一个 Google Cloud 项目中启用 Gmail API，创建**桌面应用** OAuth 客户端并下载 JSON。个人账号可参考 [Google 的个人用途设置](https://support.google.com/cloud/answer/15544987#quick_setup_for_personal_use)。

在能打开浏览器并显示二维码的电脑上运行下面的命令。将示例路径和邮箱地址替换为自己的信息，授权时选择指定的 Gmail 账号。授权工具需要 Python 3.10 或更新版本。

```sh
git clone https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge.git
cd wechat-gmail-dots-bridge
python3 -m venv .venv
. .venv/bin/activate
python -m pip install 'qrcode[pil]==8.2'

export BRIDGE_DATA_DIR="$HOME/.local/share/wechat-dots-bridge"
umask 077
mkdir -p "$BRIDGE_DATA_DIR"
chmod 700 "$BRIDGE_DATA_DIR"
python bridge.py --data-dir "$BRIDGE_DATA_DIR" authorize-gmail \
  --client /path/to/oauth-client.json \
  --account your-gmail@example.com --dotmail your-dotmail@example.com
python bridge.py --data-dir "$BRIDGE_DATA_DIR" login-wechat
```

在浏览器中打开命令输出的 Google 授权链接，再用微信扫描生成的二维码并确认。Gmail 回调使用当前电脑的 `127.0.0.1:8765`。完成后，数据目录中会生成 `gmail.json` 和 `wechat.json`。

Google 授权包含 `gmail.send` 和邮箱的 `gmail.readonly` 权限。可在 Gmail 中为指定 Dotmail 发件人设置筛选器和专用标签，并把标签 ID 写入 `gmail.json`，以限定程序的常规查询和处理范围。桥接程序已运行过时，首次启用或更换标签会按指定发件人和时间范围补查切换前未处理的邮件，这部分邮件无需带该标签。Google 授权范围仍覆盖邮箱。配置步骤见 [Gmail 收件与推送配置](c/README.md#gmail-实时回信)。

## 在 Linux 服务器运行

以下命令以 Ubuntu 为例。先从授权电脑将两个凭据文件复制到服务器，示例中的服务器地址需要替换。

```sh
SERVER=user@server.example
ssh "$SERVER" 'umask 077; mkdir -p "$HOME/bridge-private" && chmod 700 "$HOME/bridge-private"'
scp "$BRIDGE_DATA_DIR/gmail.json" "$BRIDGE_DATA_DIR/wechat.json" \
  "$SERVER:bridge-private/"
```

在服务器上构建 C 程序并安装。

```sh
sudo apt-get update
sudo apt-get install -y git build-essential pkg-config libcurl4-openssl-dev \
  libsqlite3-dev libssl-dev libjson-c-dev libxml2-dev libetpan-dev
git clone https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge.git
cd wechat-gmail-dots-bridge
make -C c

sudo useradd --system --user-group --shell /usr/sbin/nologin wechat-dots-bridge
sudo install -d /opt/wechat-dots-bridge
sudo install -m 0755 c/build/wechat-dots-bridge /opt/wechat-dots-bridge/wechat-dots-bridge
sudo install -d -m 0700 -o wechat-dots-bridge -g wechat-dots-bridge /var/lib/wechat-dots-bridge
sudo install -m 0600 -o wechat-dots-bridge -g wechat-dots-bridge \
  ~/bridge-private/gmail.json ~/bridge-private/wechat.json /var/lib/wechat-dots-bridge/
```

创建 systemd 服务并启动。

```sh
sudo tee /etc/systemd/system/wechat-dots-bridge.service >/dev/null <<'EOF'
[Unit]
Description=WeChat and Dotmail bridge
Wants=network-online.target
After=network-online.target

[Service]
User=wechat-dots-bridge
Group=wechat-dots-bridge
UMask=0077
ExecStart=/opt/wechat-dots-bridge/wechat-dots-bridge --data-dir /var/lib/wechat-dots-bridge run
Restart=on-failure
RestartSec=10s

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl daemon-reload
sudo systemctl enable --now wechat-dots-bridge.service
sudo systemctl status wechat-dots-bridge.service
```

确认服务正常启动后，可以删除服务器暂存目录中的凭据副本并查看日志。

```sh
rm -- "$HOME/bridge-private/gmail.json" "$HOME/bridge-private/wechat.json"
sudo journalctl -u wechat-dots-bridge.service -f
```

登录绑定的微信账号，在与助手的私聊中发送文字或文件即可。回复使用最近一条微信消息的 24 小时上下文，过期后发送「查结果」可刷新上下文并接收待转发的回复。

要启用 Gmail Pub/Sub，按 [推送配置](c/README.md#gmail-实时回信) 创建主题、订阅和服务账号，把生成的 `pubsub.json` 以 `0600` 权限放进服务的数据目录，再重启服务。未配置推送时程序按上述间隔搜索 Gmail，查到邮件的时间也受 Gmail 搜索索引影响。配置和使用独立微信 C 组件的方法也在 [C 组件说明](c/README.md#微信-c-组件) 中。

`gmail.json` 和 `wechat.json` 包含长期授权凭据，`pubsub.json` 包含服务账号私钥。数据库和附件暂存目录也包含私人数据，请将它们保存在仓库外。可从 [v2.0.0 发布页](https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge/releases/tag/v2.0.0) 获取 Linux AMD64 可执行文件。

## 性能测试

在 WSL Ubuntu x86_64 的相同两个逻辑 CPU 上，使用 v2.0.0 发布对象重新链接，并通过本机 TLS 模拟 Gmail、Pub/Sub、微信接口。每项运行 3 次，表中为中位数。

| 测试项目 | v2.0.0 |
| --- | ---: |
| 空闲来信可见到微信收到正文 | 7.83 毫秒 |
| 微信到 Gmail，8 MiB 附件 | 218.10 毫秒 |
| Gmail 到微信，8 MiB 附件 | 152.58 毫秒 |
| 双向各传 8 MiB 时桥进程峰值 RSS | 18.55 MiB |

空闲来信在一次空邮箱检查约 100 毫秒后注入。测试包含桥接程序的调度和队列等待，公网传输、真实 Gmail 索引和 Dots 处理时间需要另行测量。

## 验证与测试

- 使用 CBMC 对部分 C 函数和附件处理进行有界检查，涵盖指针与算术等属性。检查使用有限输入和存储等外部行为的模型假设。
- 通过 AddressSanitizer、UndefinedBehaviorSanitizer 和 LeakSanitizer 检测构建。
- 单元及集成测试检查了 Base64、双向各 8 MiB 附件、通知处理和进程中断后的恢复。网络测试使用本机模拟的 Gmail、Pub/Sub、微信和 CDN。
- 故障注入测试涵盖数据库、网络、启动与附件暂存过程。
- GCC 覆盖构建合并集成与故障测试结果，7 个 C 文件的行覆盖率为 91.46%（5,054 / 5,526），分支覆盖率为 75.95%（3,904 / 5,140）。
