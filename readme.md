# WeChat Dots Bridge

通过微信向 Dots 发送文字和文件，并接收邮箱返回的正文和附件。C 常驻进程支持通用 IMAP/SMTP、Gmail API 与 Pub/Sub，以及腾讯微信 iLink 协议。

## 功能

- 将绑定微信账号的私聊消息转发到指定的 Dotmail 邮箱，文件作为邮件附件发送。
- 将 Dots 的回复和附件发回微信，去掉邮件中的模板署名和历史引用。
- 收信时核验完整发件人、收件人和接收服务器的邮件认证结果。IMAP 读取指定文件夹，Gmail 排除垃圾邮件、回收站和已发送邮件。
- 收到 IMAP IDLE 或 Gmail Pub/Sub 通知后立即同步。IMAP IDLE 可用时每十分钟补查；未支持 IDLE 时平时每秒查收，确认发信后最多两分钟内每 100 毫秒查收。Gmail 使用相同的每秒及忙时补查节奏。实际频率受网络、服务响应和配额影响。
- 已知大小的小文件优先使用内存缓冲，较大或未知大小的文件暂存到磁盘。失败的暂存文件可用于重试，转发成功或确认源文件不可获取后清理。
- 发送状态和待投递消息保存在 SQLite 数据库中，进程重启后继续处理。

## 准备授权

按所选邮箱方式准备凭据，并将微信绑定到同一私有数据目录。

### 通用 IMAP/SMTP 账号

准备邮箱服务商提供的 IMAP、SMTP 地址、端口和授权方式，并让 Dots 认可 `account` 对应的发件地址。密码模式可填写服务商提供的应用专用密码或授权码；OAuth2 模式见 [通用协议配置](c/README.md#通用-imapsmtp)。

在能显示二维码的电脑上准备私有数据目录并绑定微信。授权工具需要 Python 3.10 或更新版本。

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
cp deploy/mail.example.json "$BRIDGE_DATA_DIR/mail.json"
chmod 600 "$BRIDGE_DATA_DIR/mail.json"
python bridge.py --data-dir "$BRIDGE_DATA_DIR" login-wechat
```

命令输出二维码文件的位置，扫码确认后会在数据目录生成 `wechat.json`。

编辑数据目录内的 `mail.json`，将示例邮箱、主机、密码和文件夹替换为自己的配置。文件夹名使用服务端的完整 UTF-8 名称。`authserv_id` 填写接收服务器可信 `Authentication-Results` 头中的认证服务标识，接收服务器应清除外来邮件伪造的同名认证结果。程序按该标识检查与 Dots 发件域对齐的 DMARC 或 DKIM 结果。TLS 支持隐式加密 `implicit` 和强制升级 `starttls`，均校验服务端证书和主机名。

`mail.json` 存在时使用通用协议。账号、服务器端点、认证用户名及收件文件夹隔离各自的状态和附件暂存。修正 `sent_mailbox` 或 `authserv_id` 后仍可恢复该账号原有任务。切换邮箱前完成对应发件地址的 Dots 授权，并保留尚未投递完成账号的数据目录。配置和授权文件更换后重启服务使其生效。

### Gmail API 账号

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

以下命令以 Ubuntu 为例。先从授权电脑将邮箱配置和微信凭据复制到服务器。`MAIL_CONFIG` 按所选方式设为 `mail.json` 或 `gmail.json`，示例中的服务器地址需要替换。OAuth2 模式还需在启动服务前按[令牌配置](c/README.md#oauth2)复制并安装令牌文件，使用自定义 CA 时同时安装对应证书文件。

```sh
SERVER=user@server.example
MAIL_CONFIG=mail.json
ssh "$SERVER" 'umask 077; mkdir -p "$HOME/bridge-private" && chmod 700 "$HOME/bridge-private"'
scp "$BRIDGE_DATA_DIR/$MAIL_CONFIG" "$BRIDGE_DATA_DIR/wechat.json" \
  "$SERVER:bridge-private/"
```

在服务器上从当前源码构建 C 程序并安装。下面安装的可执行文件包含通用协议功能。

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
MAIL_CONFIG=mail.json
sudo install -m 0600 -o wechat-dots-bridge -g wechat-dots-bridge \
  "$HOME/bridge-private/$MAIL_CONFIG" "$HOME/bridge-private/wechat.json" /var/lib/wechat-dots-bridge/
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
rm -- "$HOME/bridge-private/$MAIL_CONFIG" "$HOME/bridge-private/wechat.json"
sudo journalctl -u wechat-dots-bridge.service -f
```

登录绑定的微信账号，在与助手的私聊中发送文字或文件即可。回复使用最近一条微信消息的 24 小时上下文，过期后发送「查结果」可刷新上下文并接收待转发的回复。

要启用 Gmail Pub/Sub，按 [推送配置](c/README.md#gmail-实时回信) 创建主题、订阅和服务账号，把生成的 `pubsub.json` 以 `0600` 权限放进服务的数据目录，再重启服务。未配置推送时程序按上述间隔搜索 Gmail，查到邮件的时间也受 Gmail 搜索索引影响。配置和使用独立微信 C 组件的方法也在 [C 组件说明](c/README.md#微信-c-组件) 中。

`mail.json`、OAuth2 令牌文件、`gmail.json` 和 `wechat.json` 包含长期授权凭据，`pubsub.json` 包含服务账号私钥。数据库和附件暂存目录也包含私人数据，请将它们保存在仓库外并保持凭据文件为 `0600`、数据目录为 `0700`。OAuth2 模式还需按[令牌配置](c/README.md#oauth2)安装对应的私有文件，再启动服务。

## 性能测试

通用邮件转发使用独立的端到端模拟测试。测量在 WSL Ubuntu 24.04 x86-64 的本机 TLS 虚拟服务上进行，桥使用两个逻辑 CPU，模拟服务另用四个，数据库与附件位于 Linux ext4。测试使用优化构建并加入本机测试路由。

文字测试向每个 TCP 方向增加 4 毫秒延迟，36 次短回显的 RTT 中位数为 8.62 毫秒。三轮结果如下，附件测试采用无附加延迟的本机回环。

| 场景 | 微信 → SMTP | IMAP → 微信 |
| --- | ---: | ---: |
| 连接就绪、空闲 5 秒后的首条，中位数 | 47.11 毫秒 | 60.56 毫秒 |
| 连续双向 24 对文字，P50 | 48.41 毫秒 | 45.52 毫秒 |
| 连续双向 24 对文字，P95 | 52.27 毫秒 | 48.72 毫秒 |
| 双向各 8 MiB 附件，无附加延迟，中位数 | 105.93 毫秒 | 156.57 毫秒 |

发件计时止于 SMTP 收到完整 DATA 终止符，收件计时从 INBOX 加入邮件到微信模拟接口收到并核对内容。SMTP 最终 250 回执、公网传输和 Dots 处理时间需要另行测量。

无附加延迟的附件测试中，桥进程空闲 RSS 为 19.94 MiB，双向传输各 8 MiB 时采样峰值的中位数为 31.09 MiB，完成后为 20.21 MiB。峰值采用 2 毫秒目标间隔采样。一次 65 秒空闲观察中，SMTP 约每 60 秒执行 NOOP，期间额外 IMAP 查询和重新认证计数均为 0。

### 附件编码路径

在 WSL Ubuntu x86-64 上用 GCC `-O2` 和同一逻辑 CPU 测量 8 MiB 原文。七轮中位数为 Gmail 附件 JSON 解析及 Base64 解码到内存 **3.544 毫秒**，Gmail 和 SMTP 共用的 MIME 折行编码 **2.837 毫秒**。两项均在内存中计时。实际转发还涉及网络请求、TLS、数据库、文件 I/O 和摘要校验。

## 验证与测试

- Gmail 附件解码用 145 种长度、四种字母表和补位组合、15 种分片方式生成 8,700 组输入，逐字节比对原文。MIME 编码输出与 OpenSSL 输出折行后的结果比对。另有 15,846 组差分样本覆盖转义、畸形输入及跨片位置，核对接受判定和成功输出。
- 重新运行 27 组 CBMC 有界模型，2,996 个检查项通过。模型覆盖收信游标、SMTP 提交、事务、通知、配额和暂存，使用有限输入与数据库、网络、时间、加密及底层库的接口假设。另有 8 组位级模型通过 189 项检查，涉及四字符解码、无效字节、流式容量及长度算术。
- 汇总 94 组主程序、组件和函数测试的 GCC 本地执行记录。全部 9 个生产 C 文件的行覆盖率为 **96.72%**（7,464 / 7,717），分支覆盖率为 **90.03%**（6,760 / 7,509）。这两项覆盖率是多个运行入口的并集。
- 按数据流不变量、目标 ABI 和指定系统或库版本的接口契约，另判定 127 条分支不可达。实测命中与已证不可达合计 **91.72%**（6,887 / 7,509），其余 622 条仍未知，含 14 条有待核实附加前提的分支。
- 位运算及编解码涉及的 13 个函数共有 200 条分支，实测命中 199 条，另 1 条由容量约束证明不可达。
