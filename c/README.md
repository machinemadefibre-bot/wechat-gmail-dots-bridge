# 微信与 Dotmail 桥接 C 组件

Linux 上的常驻进程，转发微信私聊和 Dots 邮件中的文字与附件。微信回信保留 Dots 的正文，邮件模板署名和历史引用由程序剥离。数据库记录去重和投递进度。

构建需要 C11 编译器、Make、pkg-config，以及 libcurl、SQLite、OpenSSL、json-c、libxml2 和 libEtPan 开发包。在 Ubuntu 上可用 `build-essential pkg-config libcurl4-openssl-dev libsqlite3-dev libssl-dev libjson-c-dev libxml2-dev libetpan-dev`。以下命令从 `c` 目录运行。

已验证的环境为 Ubuntu 24.04 x86-64 和 libEtPan 1.9.4（`libetpan.so.20`）。IMAP 通知处理使用该库导出的响应解析接口。

```sh
make
./build/wechat-dots-bridge --data-dir /path/to/bridge-data
```

数据目录包含 `wechat.json` 与所选邮箱的 `mail.json` 或 `gmail.json`，以及运行时创建的 SQLite 数据库。首次授权和完整的 Linux 安装步骤见[项目说明](../readme.md)。

systemd 服务的 `ExecStart` 使用 C 程序及数据目录。例如，安装到 `/opt/wechat-dots-bridge` 和 `/var/lib/wechat-dots-bridge` 后使用以下配置。

```ini
ExecStart=/opt/wechat-dots-bridge/wechat-dots-bridge --data-dir /var/lib/wechat-dots-bridge run
```

使用 `systemctl status wechat-dots-bridge.service` 检查进程，使用 `sudo journalctl -u wechat-dots-bridge.service -f` 查看服务日志。

处理附件的线程分别使用一个内存缓存池，每池按需分配，容量为 1,000,000 字节。尺寸已知的小附件优先使用对应池中的空间。大附件、尺寸未知的附件或缓存不足时，文件数据按块写入数据目录里的私有暂存目录。正文在 2,048 字节热缓冲之外仍在内存里扩容。

首次收信已经取得较大的内嵌附件时，程序直接用该副本完成本地暂存。中断后，下次从源重新读取并逐块核对已保存的前缀。完整暂存可以直接重用。只有确认转发成功，或确认源文件已不可获取时才清理源暂存。小附件在程序收到失败时才持久化，进程被强制中止会丢失尚在内存里的部分。暂存空间随数据目录一起保管。

微信收件、邮箱发信、邮箱收件与微信回信各在线程中工作，通知等待使用独立线程。每个线程复用自己的连接，DNS 与 TLS 会话缓存可共享。发信线程在空闲期间按令牌有效期提前续期。

## 通用 IMAP/SMTP

从当前源码构建 C 程序，将 [mail.example.json](../deploy/mail.example.json) 复制到仓库外的数据目录，命名为 `mail.json` 并填写实际配置。`wechat.json` 可由 `python bridge.py --data-dir DATA_DIR login-wechat` 单独生成。`mail.json` 存在时程序选择通用协议，Gmail API 使用 `gmail.json`。

`account` 是邮件的发件地址，也是回信收件地址。`dotmail` 是 Dots 的完整邮箱地址。Dots 需认可该账号发送的任务。`imap` 和 `smtp` 分别配置 `host`、`port`、`tls`、`username` 和 `password`，`username` 省略时使用 `account`。`tls` 采用 `implicit` 或 `starttls`，连接会验证证书链和主机名，并在 TLS 建立后发送认证信息。`ca_file` 可指定自己的 PEM 信任证书文件，相对路径以数据目录为起点。

`imap.mailbox` 是收件文件夹，默认为 `INBOX`。`sent_mailbox` 用于核对 SMTP 发送结果，默认为 `Sent`。两项使用服务端的完整 UTF-8 文件夹名，例如服务端命名为 `已发送` 时直接填写该名称，程序转换为协议所需编码。账号、收发端点、认证用户名和收件文件夹共同隔离状态，修正发件箱名称或 `authserv_id` 会继续使用该账号已有任务。

`authserv_id` 是接收服务器写入的可信 `Authentication-Results` 服务标识，接收服务器应清除伪造的同名外来认证头。认证依据该服务器处理后的结果，程序核对完整发件人和收件人，并检查与指定发件域对齐的 DMARC 或 DKIM 结果。多个同名受信认证头会一起核验，其中明确的 DMARC 失败会拒绝该邮件。

IMAP 使用 UIDVALIDITY 和 UID 保存扫描进度，待发回信及附件信息落入 SQLite 后才推进游标。收信起点按服务端的秒精度处理，包含启动同秒的符合条件来信。完整原信的 SHA-256 用于去重，相同 Message-ID 下内容不同的回信仍分别处理。原信按块暂存，转发过程可从已保留的原信恢复附件。邮件重新编号或远端删除后，已保留的原信可继续用于发送。原信在最后一项微信回信确认成功后通过事务登记并清理，重启会继续未完成的清理。

服务器支持 IDLE 时使用阻塞通知等待，并每十分钟补查。连接中断后退避重连，重新选择文件夹时触发同步。服务器未支持 IDLE 时按每秒一次查收，发信后的两分钟内改为每 100 毫秒一次，有效回信或到期后恢复。

发送队列空闲时，程序提前建立并认证 SMTP 连接，每 60 秒用 NOOP 维护连接，附件通过流式 MIME 编码发送。只刷新微信会话上下文时继续预热，真实任务入队后优先发送，并可中断尚未完成的维护请求。维护失败会退避，正常发信仍独立尝试。

### OAuth2

需要 OAuth2 的邮箱可在 `mail.json` 顶层加入以下对象，并使用邮箱服务商要求的客户端、令牌地址和权限范围。两个协议端点将使用 XOAUTH2。首次交互授权由服务商的授权流程完成，取得该邮箱的刷新令牌后写入私有文件。

```json
{
  "oauth2": {
    "token_url": "https://login.example.com/oauth2/token",
    "client_id": "replace-with-client-id",
    "token_file": "mail-oauth2.json",
    "scope": "replace-with-provider-required-scope"
  }
}
```

示例对象合并到现有 `mail.json` 的顶层。`client_secret` 按客户端注册方式填写，采用 OAuth2 时可移除两个端点的 `password`。在数据目录首次建立令牌文件，内容为授权流程返回的刷新令牌。

```json
{
  "refresh_token": "replace-with-refresh-token"
}
```

`token_file` 默认是数据目录内的 `mail-oauth2.json`，相对路径以数据目录为起点。文件和相邻的锁、恢复记录由服务账号保管，令牌文件权限设为 `0600`。部署时将它与 `mail.json`、`wechat.json` 一起安装到私有数据目录并设置同一服务账号所有权。

使用默认文件名时，在授权电脑上把令牌文件复制到已准备的服务器暂存目录。`SERVER`、`BRIDGE_DATA_DIR` 和 `BRIDGE_STAGE` 使用项目安装步骤中设置的值。Windows PowerShell 命令见[项目安装步骤](../readme.md#3-部署到-ubuntu-服务器)。

```sh
scp "$BRIDGE_DATA_DIR/mail-oauth2.json" "${SERVER}:${BRIDGE_STAGE:?}/"
```

在服务器上、首次启动服务前安装该文件。安装会替换服务器上的同名文件，现有令牌可能已经轮换，请按需预先保管。确认服务正常后，可以删除暂存目录中的副本。

```sh
sudo install -m 0600 -o wechat-dots-bridge -g wechat-dots-bridge \
  "$HOME/${BRIDGE_STAGE:?}/mail-oauth2.json" /var/lib/wechat-dots-bridge/
```

程序复用未到刷新时间的访问令牌，通过文件锁串行刷新，保存服务商返回的轮换刷新令牌。访问令牌和恢复记录绑定来源账号、两端认证用户名、主机、端口、TLS 方式，以及 OAuth 令牌端点、客户端和权限范围。认证拒绝会使被拒的令牌失效并重新获取。服务商未返回有效期时，在认证拒绝后刷新。

恢复记录先持久化，再原子替换令牌文件。恢复时核对记录对应的父授权和轮换代次，已确认被新授权替代的记录会被清理。文件读取、分配或摘要计算失败时保留恢复状态并等待重试。

重新授权或切换账号时，停止服务后将该账号新取得的刷新令牌写成上述初始文件，保持服务账号所有权与 `0600` 权限，再启动服务。程序会按新授权归属核对已有恢复记录。令牌文件及相邻的 `.lock`、`.pending` 文件随私有数据目录保管。

### SMTP 结果不明时

邮件使用确定性的 Message-ID。SMTP 在正文提交后断开且未得到明确回执时，任务保留为 `unknown`，附件继续保留。程序按 Message-ID 核对 `sent_mailbox` 中的发信记录。发信服务是否自动保存发件箱副本取决于邮箱服务。

需要人工确认时，先停止服务，再列出当前账号的待确认任务。命令输出任务 ID、Message-ID、尝试时间和状态。

```sh
sudo systemctl stop wechat-dots-bridge.service
sudo -u wechat-dots-bridge /opt/wechat-dots-bridge/wechat-dots-bridge \
  --data-dir /var/lib/wechat-dots-bridge pending-smtp
```

根据发件箱、服务商记录或 Dots 收件结果查到确切结果后，选择一项处理。将 `TASK_ID` 替换为上一步列出的任务 ID。确认已经发送时登记完成并触发该任务的附件暂存清理。

```sh
sudo -u wechat-dots-bridge /opt/wechat-dots-bridge/wechat-dots-bridge \
  --data-dir /var/lib/wechat-dots-bridge resolve-smtp TASK_ID sent
```

确认尚未发送时，将该任务恢复为待发送，保留附件供重新启动后使用。

```sh
sudo -u wechat-dots-bridge /opt/wechat-dots-bridge/wechat-dots-bridge \
  --data-dir /var/lib/wechat-dots-bridge resolve-smtp TASK_ID retry
```

完成所选确认操作后启动服务继续收发。

```sh
sudo systemctl start wechat-dots-bridge.service
```

恢复命令持有同一进程锁，核对当前账号绑定，并在事务中仅修改仍处于 `unknown` 的任务。

## Gmail 实时回信

在 Gmail OAuth 客户端所属的 Google Cloud 项目里创建主题、订阅和专用服务账号。下面的命令可在安装了 `gcloud` 且有项目管理权限的电脑上运行。将项目 ID 替换为自己的项目 ID，资源名称需与命令中的名称一致。

```sh
PROJECT=your-google-cloud-project-id
SUBSCRIBER="wechat-dots-reader@${PROJECT}.iam.gserviceaccount.com"
umask 077
mkdir -p "$HOME/.local/share/wechat-dots-bridge"
chmod 700 "$HOME/.local/share/wechat-dots-bridge"
PUBSUB_KEY_DIR="$(mktemp -d "$HOME/.local/share/wechat-dots-bridge/.pubsub-key.XXXXXXXX")"
gcloud services enable gmail.googleapis.com pubsub.googleapis.com iam.googleapis.com --project="$PROJECT"
gcloud pubsub topics create wechat-dots-gmail --project="$PROJECT"
gcloud pubsub topics add-iam-policy-binding wechat-dots-gmail --project="$PROJECT" \
  --member=serviceAccount:gmail-api-push@system.gserviceaccount.com --role=roles/pubsub.publisher
gcloud pubsub subscriptions create wechat-dots-gmail-bridge --topic=wechat-dots-gmail \
  --ack-deadline=60 --project="$PROJECT"
gcloud iam service-accounts create wechat-dots-reader --project="$PROJECT"
gcloud pubsub subscriptions add-iam-policy-binding wechat-dots-gmail-bridge --project="$PROJECT" \
  --member="serviceAccount:$SUBSCRIBER" --role=roles/pubsub.subscriber
umask 077
gcloud iam service-accounts keys create "${PUBSUB_KEY_DIR:?}/pubsub.json" --iam-account="$SUBSCRIBER" --project="$PROJECT"
```

从生成密钥的电脑将文件复制到服务器。将示例服务器地址替换为自己的地址。命令会为本次安装创建独立的私有暂存目录，并进入服务器。

```sh
SERVER=user@server.example
PUBSUB_STAGE="$(ssh "$SERVER" 'umask 077; mktemp -d .wechat-dots-pubsub.XXXXXXXX')"
if ! printf '%s\n' "$PUBSUB_STAGE" | grep -Eq '^\.wechat-dots-pubsub\.[A-Za-z0-9]{8}$'; then
  printf '%s\n' '无法创建服务器暂存目录。'
  PUBSUB_STAGE=
fi
scp "${PUBSUB_KEY_DIR:?}/pubsub.json" "${SERVER}:${PUBSUB_STAGE:?}/"
ssh -t "$SERVER" "PUBSUB_STAGE=${PUBSUB_STAGE:?}" bash -i
```

在服务器上将密钥安装到服务的数据目录，然后重启服务。安装会替换已有的同名 `pubsub.json`，请按需预先保管。

```sh
sudo install -m 0600 -o wechat-dots-bridge -g wechat-dots-bridge \
  "$HOME/${PUBSUB_STAGE:?}/pubsub.json" /var/lib/wechat-dots-bridge/
sudo systemctl restart wechat-dots-bridge.service
sudo systemctl status wechat-dots-bridge.service
```

确认服务正常启动后，可以删除服务器暂存目录中的密钥副本并查看日志。

```sh
rm -- "$HOME/${PUBSUB_STAGE:?}/pubsub.json"
rmdir -- "$HOME/${PUBSUB_STAGE:?}"
sudo journalctl -u wechat-dots-bridge.service -f
```

进程会自动登记 Gmail watch。日志出现「首批通知已同步并确认」表示首批通知对应的同步检查已完成并确认通知。密钥文件应保存在仓库外。

若只想监控 Dots，在 Gmail 设置中创建专用标签和筛选器，将来自指定完整 Dotmail 地址的邮件自动加上该标签。打开 [Gmail 标签列表 API](https://developers.google.com/workspace/gmail/api/reference/rest/v1/users.labels/list) 的交互工具，使用同一 Gmail 账号授权并将 `userId` 设为 `me`，在结果中找到标签名对应的 `id`。将 `"label_id": "标签 ID"` 加入私有 `gmail.json` 的顶层对象，保持 JSON 格式有效，然后重启服务并检查「已核验专用收件标签」。程序会限定推送、增量读取和常规补查范围，仍逐封核验发件人、收件人及邮件认证。桥接程序已运行过时，首次启用或更换标签会按指定发件人和时间范围补查切换前未处理的邮件，这部分邮件无需带该标签。发信结果不明时按原邮件标识查发件箱。

尚未创建筛选器时，可在私有 `gmail.json` 里设 `"sender_only": true`，只按配置的完整发件地址搜索。此时推送只唤醒搜索，程序不会枚举其他邮件。搜索结果可能有索引延迟，程序保留一小时重叠区间，并每十分钟从桥接起点按同一发件人核对。切换到标签模式时移除 `sender_only` 并填写 `label_id`。

重新授权可能覆盖 `gmail.json`，请保留收件设置。同一数据库会记住已验证的标签或发件人模式，标签失效时等待修复。没有收件设置和历史选择时采用默认收件模式。

程序通过出站 HTTPS 长请求接收通知，自动归档的回信也可处理。历史游标和待投递队列写入 SQLite 后才确认通知。首次登记或历史游标失效时，在当前范围内按 Gmail 收件时间从新到旧分页重建，再补上重建期间的变动。[Gmail 邮件排序](https://developers.google.com/workspace/gmail/api/guides/list-messages) · [Gmail 同步指南](https://developers.google.com/workspace/gmail/api/guides/sync)

watch 按剩余有效期的一半或 24 小时后安排续订，取两者中较早的时间。推送到达立即查收，平时每秒核对一次，每十分钟补查一次。Gmail 确认发信后立即查收，此后两分钟每 100 毫秒查一次。收到最近发信后的有效回信（含纯附件）或到期后恢复每秒一次。再次发信会重计两分钟。重启和发件箱核对仅恢复剩余时间。请求串行执行，实际频率受 Gmail 响应时间影响。未配置推送时按同样节奏查收。可用 `SIGUSR1` 立即触发同步。[Gmail 推送通知](https://developers.google.com/workspace/gmail/api/guides/push) · [Pub/Sub 拉取订阅](https://cloud.google.com/pubsub/docs/pull)

进程按 [Gmail REST 配额](https://developers.google.com/workspace/gmail/api/guides/quotas) 估算各线程最近一分钟的请求成本，包含分页和失败重试。默认每分钟 6,000 单位，私有 `gmail.json` 中可用正整数 `quota_per_minute` 覆盖为实际额度。单页增量核对平时约 120 单位/分钟，快查约 1,200，发件人搜索对应为 300 和 3,000。额度紧张时先放慢空闲检查，优先保障快查和收发，额度释放后自动恢复。低于 100 单位时无法登记 watch 或发信。日志记录实际同步频率和本进程估算量，其他客户端消耗及重启前用量由 Google 限流响应、`Retry-After` 和退避处理。

微信使用腾讯 iLink 长轮询。Gmail 使用授权邮箱的 Gmail API。 [腾讯 iLink 协议](https://github.com/Tencent/openclaw-weixin/blob/main/docs/protocol.md) · [Gmail API](https://developers.google.com/workspace/gmail/api/reference/rest)

## 微信 C 组件

`make ilink` 生成 `build/libwechat-ilink.a`。桥接程序直接调用同一组件。其他 C 程序可以包含 `wechat_ilink.h` 并链接静态组件与 libcurl、OpenSSL libcrypto、json-c。

```sh
cc $(pkg-config --cflags libcurl libcrypto json-c) -I. main.c \
  build/libwechat-ilink.a $(pkg-config --libs libcurl libcrypto json-c) -o my-wechat-client
```

应用在启动工作线程前调用 `curl_global_init`，在线程退出并关闭组件后调用 `curl_global_cleanup`。一个组件句柄一次由一个线程使用。组件接受已授权配置，也可获取二维码和检查配对状态。调用者负责显示二维码和保存确认后的授权配置。

返回 `int` 的方法以 `0` 表示成功。输出参数先置零，调用者用 `json_object_put`、`attachment_clear` 或 `bytes_clear` 释放返回的数据。账号和 Bot 标识等字符串在对应句柄关闭前有效。轮询返回服务端游标和消息，应用自行保存游标并选择要处理的消息。
