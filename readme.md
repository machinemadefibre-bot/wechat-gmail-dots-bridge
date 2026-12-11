# WeChat Dots Bridge

通过微信私聊向 Dots 发送文字和文件，并接收 Dots 的邮件回复和附件。桥接服务使用 C 编写，支持 Gmail API 和通用 IMAP/SMTP，可在 Linux 服务器上常驻运行。

```text
微信私聊  ⇄  WeChat Dots Bridge  ⇄  Gmail 或 IMAP/SMTP 邮箱  ⇄  Dots
```

## 功能

- 将绑定微信账号的私聊转成邮件发给指定 Dotmail，微信文件作为邮件附件。
- 把 Dots 的正文和附件发回微信，并去掉邮件模板署名和历史引用。程序不发送额外的转发确认消息。
- 支持 Gmail Pub/Sub 和 IMAP IDLE 通知，并在必要时补查。邮件收发、队列与恢复进度保存在本地 SQLite 数据库中。
- 已知大小的小文件优先使用内存缓存。大文件、未知大小或缓存不足时按块暂存到磁盘，发送成功或确认源文件不可获取后清理。
- 通用邮箱支持应用专用密码和 OAuth 2.0，连接会校验证书链和主机名。

## 准备

需要一个能够接收 Dots 回复的邮箱，并将该邮箱设置为 Dots 认可的发件地址。安装过程还需要 Git、Python 3.10 或更新版本，以及用于扫码的微信。

预编译程序在 **Ubuntu 24.04 x86-64** 环境下验证。其他 Linux 环境可以参考下面的源码构建步骤。

## 1. 绑定微信

在能够显示二维码的电脑上执行。Ubuntu 授权电脑可先安装 `git`、`python3` 和 `python3-venv`。以下命令为本次授权创建新的本机数据目录并显示路径。使用已有目录重新授权时，扫码和 Gmail 授权会替换对应的 JSON 文件，请按需预先保管原配置。Linux 或 macOS 使用以下命令。

```sh
git clone https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge.git
cd wechat-gmail-dots-bridge
python3 -m venv .venv
.venv/bin/python -m pip install 'qrcode[pil]==8.2'

umask 077
mkdir -p "$HOME/.local/share"
BRIDGE_DATA_DIR="$(mktemp -d "$HOME/.local/share/wechat-dots-bridge.XXXXXXXX")"
export BRIDGE_DATA_DIR
printf '本次授权目录：%s\n' "${BRIDGE_DATA_DIR:?}"
.venv/bin/python bridge.py --data-dir "${BRIDGE_DATA_DIR:?}" login-wechat
```

Windows PowerShell 使用以下命令。

```powershell
git clone https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge.git
Set-Location wechat-gmail-dots-bridge
python -m venv .venv
.\.venv\Scripts\python.exe -m pip install 'qrcode[pil]==8.2'

$BridgeDataParent = Join-Path $HOME '.local\share'
New-Item -ItemType Directory -Path $BridgeDataParent -Force | Out-Null
$BridgeDataDir = Join-Path $BridgeDataParent ('wechat-dots-bridge-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $BridgeDataDir -ErrorAction Stop | Out-Null
Write-Output $BridgeDataDir
.\.venv\Scripts\python.exe bridge.py --data-dir $BridgeDataDir login-wechat
```

打开命令输出的二维码图片，用微信扫码并确认。成功后，数据目录中会生成 `wechat.json`。

## 2. 配置邮箱

选择 Gmail API 或通用 IMAP/SMTP 其中一种。数据目录存在 `mail.json` 时，程序使用通用协议。配置文件更换后需要重启服务。

### Gmail API

在 Google Cloud 项目中启用 Gmail API，配置 OAuth 同意屏幕，创建**桌面应用** OAuth 客户端并下载其 JSON 文件。个人用途可以参考 [Google 个人用途设置](https://support.google.com/cloud/answer/15544987#quick_setup_for_personal_use)。使用个人模式时，需要用创建应用的 Google 账号授权。应用处于 External 测试状态时，需要把授权的 Gmail 账号添加为测试用户。

将下面的客户端文件路径、Gmail 地址和 Dotmail 地址换成自己的信息。

在 Linux 或 macOS 终端执行。

```sh
.venv/bin/python bridge.py --data-dir "${BRIDGE_DATA_DIR:?}" authorize-gmail \
  --client /path/to/oauth-client.json \
  --account you@example.com --dotmail dots@example.com
```

在 Windows PowerShell 执行。

```powershell
.\.venv\Scripts\python.exe bridge.py --data-dir $BridgeDataDir authorize-gmail `
  --client 'C:\path\to\oauth-client.json' `
  --account you@example.com --dotmail dots@example.com
```

在本机浏览器中打开命令输出的授权链接，选择与 `--account` 相同的 Gmail 账号。回调地址使用 `127.0.0.1:8765`，完成后生成 `gmail.json`。授权包含 `gmail.send` 和整个邮箱的 `gmail.readonly` 权限。

可选配置 Gmail 专用标签和 Pub/Sub，以便收到通知后立即同步。配置步骤见 [Gmail 收件与推送](c/README.md#gmail-实时回信)。

### 通用 IMAP/SMTP

将 [mail.example.json](deploy/mail.example.json) 复制为数据目录中的 `mail.json`，填写邮箱地址、服务器、端口、用户名与应用专用密码。复制会替换同名文件，使用已有数据目录时请按需先保管原配置。

在 Linux 或 macOS 终端执行。

```sh
cp deploy/mail.example.json "${BRIDGE_DATA_DIR:?}/mail.json"
chmod 600 "${BRIDGE_DATA_DIR:?}/mail.json"
```

在 Windows PowerShell 执行。

```powershell
Copy-Item deploy/mail.example.json (Join-Path $BridgeDataDir 'mail.json')
```

`account` 是发件和接收回信的邮箱地址，`dotmail` 是 Dots 的完整邮箱地址。`imap.mailbox` 和 `sent_mailbox` 使用邮箱服务器显示的完整文件夹名。`tls` 可选 `implicit` 或 `starttls`。

`authserv_id` 填接收服务器可信 `Authentication-Results` 头中的服务标识。接收服务器需要清除外来邮件伪造的同名认证结果。程序核验发件人、收件人，以及与 Dotmail 发件域对齐的 DMARC 或 DKIM 结果。

[通用邮箱和 OAuth 2.0 配置](c/README.md#通用-imapsmtp) · [SMTP 发送结果不明时的处理](c/README.md#smtp-结果不明时)

## 3. 部署到 Ubuntu 服务器

先把所选邮箱配置和 `wechat.json` 从授权电脑复制到服务器。下面的 `MAIL_CONFIG` 使用 `gmail.json` 或 `mail.json`，服务器地址需自行替换。命令会为本次安装创建独立的私有暂存目录。

在 Linux 或 macOS 终端执行。

```sh
SERVER=user@server.example
MAIL_CONFIG=gmail.json
BRIDGE_STAGE="$(ssh "$SERVER" 'umask 077; mktemp -d .wechat-dots-bridge.XXXXXXXX')"
if ! printf '%s\n' "$BRIDGE_STAGE" | grep -Eq '^\.wechat-dots-bridge\.[A-Za-z0-9]{8}$'; then
  printf '%s\n' '无法创建服务器暂存目录。'
  BRIDGE_STAGE=
fi
scp "$BRIDGE_DATA_DIR/$MAIL_CONFIG" "$BRIDGE_DATA_DIR/wechat.json" \
  "${SERVER}:${BRIDGE_STAGE:?}/"
```

在 Windows PowerShell 执行。

```powershell
$BridgeServer = 'user@server.example'
$BridgeMailConfig = 'gmail.json'
$BridgeStageOutput = @(ssh $BridgeServer 'umask 077; mktemp -d .wechat-dots-bridge.XXXXXXXX')
if ($LASTEXITCODE -ne 0 -or $BridgeStageOutput.Count -ne 1 -or
    $BridgeStageOutput[0] -cnotmatch '^\.wechat-dots-bridge\.[A-Za-z0-9]{8}$') {
  throw '无法创建服务器暂存目录'
}
$BridgeStage = $BridgeStageOutput[0]
scp (Join-Path $BridgeDataDir $BridgeMailConfig) (Join-Path $BridgeDataDir 'wechat.json') `
  "${BridgeServer}:${BridgeStage}/"
```

通用邮箱使用 OAuth 2.0 时，还需复制刷新令牌。使用默认文件名时，Linux 或 macOS 执行以下命令。

```sh
scp "$BRIDGE_DATA_DIR/mail-oauth2.json" "${SERVER}:${BRIDGE_STAGE:?}/"
```

在 Windows PowerShell 执行。

```powershell
scp (Join-Path $BridgeDataDir 'mail-oauth2.json') "${BridgeServer}:${BridgeStage}/"
```

自定义 `token_file` 时，按实际路径复制。详情见[令牌配置](c/README.md#oauth2)。Gmail Pub/Sub 的服务账号文件按[推送配置](c/README.md#gmail-实时回信)单独安装。

从授权电脑连接到服务器。Linux 或 macOS 执行以下命令。

```sh
ssh -t "$SERVER" "BRIDGE_STAGE=${BRIDGE_STAGE:?}" bash -i
```

在 Windows PowerShell 执行。

```powershell
ssh -t $BridgeServer "BRIDGE_STAGE=$BridgeStage" bash -i
```

接下来的命令在服务器上运行。安装运行依赖，下载程序和校验文件。

```sh
sudo apt-get update
sudo apt-get install -y ca-certificates curl libcurl4t64 libsqlite3-0 \
  libssl3t64 libjson-c5 libxml2 libetpan20t64
curl -fLO https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge/releases/latest/download/wechat-dots-bridge-linux-amd64
curl -fLO https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge/releases/latest/download/SHA256SUMS
sha256sum -c SHA256SUMS
```

确认校验结果为 `OK`，再安装程序和凭据。这里的 `MAIL_CONFIG` 要与复制时选用的文件一致。安装会替换服务器上同名的程序和凭据，已有文件请按需预先保管。更新正在运行的服务时，先执行 `sudo systemctl stop wechat-dots-bridge.service`，安装完成后再启动。安装失败时保留本次暂存文件以便重试。

```sh
if ! id wechat-dots-bridge >/dev/null 2>&1; then
  sudo useradd --system --user-group --shell /usr/sbin/nologin wechat-dots-bridge
fi
sudo install -d -m 0755 /opt/wechat-dots-bridge
sudo install -m 0755 wechat-dots-bridge-linux-amd64 /opt/wechat-dots-bridge/wechat-dots-bridge
sudo install -d -m 0700 -o wechat-dots-bridge -g wechat-dots-bridge /var/lib/wechat-dots-bridge

MAIL_CONFIG=gmail.json
sudo install -m 0600 -o wechat-dots-bridge -g wechat-dots-bridge \
  "$HOME/${BRIDGE_STAGE:?}/$MAIL_CONFIG" "$HOME/${BRIDGE_STAGE:?}/wechat.json" /var/lib/wechat-dots-bridge/
```

使用默认文件名的通用邮箱 OAuth 2.0，还需在首次启动服务前安装令牌。安装会替换服务器上的同名文件，现有令牌可能已经轮换，请按需预先保管。

```sh
sudo install -m 0600 -o wechat-dots-bridge -g wechat-dots-bridge \
  "$HOME/${BRIDGE_STAGE:?}/mail-oauth2.json" /var/lib/wechat-dots-bridge/
```

创建并启动 systemd 服务。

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
sudo systemctl enable wechat-dots-bridge.service
sudo systemctl restart wechat-dots-bridge.service
sudo systemctl status wechat-dots-bridge.service
```

服务启动后，可删除本次暂存的邮箱配置和微信凭据副本。

```sh
rm -- "$HOME/${BRIDGE_STAGE:?}/$MAIL_CONFIG" "$HOME/${BRIDGE_STAGE:?}/wechat.json"
```

如果本次复制并安装了默认文件名的 OAuth 2.0 令牌，也可删除该暂存副本。

```sh
rm -- "$HOME/${BRIDGE_STAGE:?}/mail-oauth2.json"
```

清理完成后，删除空暂存目录并查看日志。

```sh
rmdir -- "$HOME/${BRIDGE_STAGE:?}"
sudo journalctl -u wechat-dots-bridge.service -f
```

### 从源码构建

在 Ubuntu 上安装依赖并编译。用生成的 `c/build/wechat-dots-bridge` 替换上面安装命令中的下载文件路径。

```sh
sudo apt-get install -y git build-essential pkg-config libcurl4-openssl-dev \
  libsqlite3-dev libssl-dev libjson-c-dev libxml2-dev libetpan-dev
git clone https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge.git
cd wechat-gmail-dots-bridge
make -C c
```

## 使用和数据

在绑定的微信机器人私聊中发送文字或文件。回复使用最近一条微信消息的 24 小时上下文。上下文过期后，发送「查结果」可以刷新并接收待转发回复。

Gmail 推送和 IMAP IDLE 收到通知后触发同步。IMAP 服务器不支持 IDLE 时，程序平时每秒查收一次，确认发信后的两分钟内最多每 100 毫秒查收一次。Gmail 按相同节奏补查，实际频率受服务响应和配额影响。

凭据文件、数据库和附件暂存目录包含私人数据。请将它们保存在仓库外，并为服务的数据目录和凭据分别设置 `0700` 与 `0600` 权限。传输未完成的暂存文件用于恢复。小附件若仍在内存中而进程被强制终止，恢复时需要重新从源端读取。

### 切换到 Gmail

如果服务当前使用通用邮箱，先为目标账号完成 Gmail 授权。安装新的 `gmail.json` 前，确认服务数据目录中已有同名文件所属账号，并按需保管原配置，然后安装新文件。服务会优先选择 `mail.json`，因此切换时需要把它移出数据目录。以下命令先创建新的私有目录保存该文件，再启动 Gmail 配置。

```sh
if sudo test -f /var/lib/wechat-dots-bridge/gmail.json && \
   sudo test -f /var/lib/wechat-dots-bridge/mail.json; then
  SAVED_MAIL_CONFIG_DIR="$(sudo mktemp -d /var/lib/wechat-dots-bridge/saved-mail.XXXXXXXX)" &&
  sudo systemctl stop wechat-dots-bridge.service &&
  sudo mv -n -- /var/lib/wechat-dots-bridge/mail.json "${SAVED_MAIL_CONFIG_DIR:?}/mail.json" &&
  printf '原配置保存在 %s\n' "$SAVED_MAIL_CONFIG_DIR" &&
  sudo systemctl start wechat-dots-bridge.service
else
  printf '%s\n' '请先检查 gmail.json 和 mail.json。'
fi
```

原账号的状态库和未完成任务会保留在数据目录中。需要处理原账号任务时，可以停止服务，将保存的 `mail.json` 放回数据目录，再启动服务。

## 性能

在 WSL Ubuntu x86-64、GCC `-O2` 和同一逻辑 CPU 上，对 8 MiB 原文运行七轮，以下为中位数。

| 内存中测量的处理环节 | 中位耗时 |
| --- | ---: |
| Gmail 附件 JSON 解析及 Base64 解码 | 3.544 毫秒 |
| Gmail 和 SMTP 共用的 MIME 折行编码 | 2.837 毫秒 |

测量在本地内存中进行，实际转发还包括网络、TLS、数据库、文件 I/O 和摘要校验。

## 验证与测试

- 汇总 94 组主程序、组件和函数测试的 GCC 执行记录。全部 9 个生产 C 文件的行覆盖率为 **96.72%**（7,464 / 7,717），分支实测覆盖率为 **90.03%**（6,760 / 7,509）。这两项覆盖率是多个运行入口的并集。
- 按数据流、目标 ABI 和指定系统或库版本的契约，另有 127 条分支被证明不可达。实测与已证不可达合计 **91.72%**（6,887 / 7,509），另有 622 条未知。
- 27 组 CBMC 有界模型的 2,996 项检查通过，另有 8 组位级模型的 189 项检查通过。模型使用有限输入及依赖接口假设。
- Gmail 附件解码对 8,700 组输入逐字节比对，并以 15,846 组差分样本核对转义、畸形输入和跨片位置。部分邮件、文件组件及 IMAP 失败后恢复测试使用 ASan、UBSan 和泄漏检查。

[详细配置和微信 C 组件](c/README.md) · [下载 Release](https://github.com/machinemadefibre-bot/wechat-gmail-dots-bridge/releases/latest)
