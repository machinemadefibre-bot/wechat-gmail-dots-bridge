# 微信与 Dotmail 桥接 C 组件

Linux 上的常驻进程，转发微信私聊和 Dots 邮件中的文字与附件。微信回信保留 Dots 的正文，邮件模板署名和历史引用由程序剥离。数据库记录去重和投递进度。

构建需要 C11 编译器、Make、pkg-config，以及 libcurl、SQLite、OpenSSL、json-c、libxml2 和 libEtPan 开发包。在 Ubuntu 上可用 `build-essential pkg-config libcurl4-openssl-dev libsqlite3-dev libssl-dev libjson-c-dev libxml2-dev libetpan-dev`。以下命令从 `c` 目录运行。

```sh
make
./build/wechat-dots-bridge --data-dir /path/to/bridge-data
```

数据目录包含授权工具生成的 `gmail.json`、`wechat.json`，以及运行时创建的 SQLite 数据库。首次授权和完整的 Linux 安装步骤见[项目说明](../readme.md)。

systemd 服务的 `ExecStart` 使用 C 程序及数据目录。例如，安装到 `/opt/wechat-dots-bridge` 和 `/var/lib/wechat-dots-bridge` 后使用以下配置。

```ini
ExecStart=/opt/wechat-dots-bridge/wechat-dots-bridge --data-dir /var/lib/wechat-dots-bridge run
```

使用 `systemctl status wechat-dots-bridge.service` 检查进程，使用 `sudo journalctl -u wechat-dots-bridge.service -f` 查看服务日志。

每个文件方向共享 1,000,000 字节缓存。尺寸已知的小附件优先用这块内存。大附件、尺寸未知的附件或缓存不足时，文件数据按块写入数据目录里的私有暂存目录。正文在 2,048 字节热缓冲之外仍在内存里扩容。

首次收信已经取得较大的内嵌附件时，程序直接用该副本完成本地暂存。中断后，下次从源重新读取并逐块核对已保存的前缀。完整暂存可以直接重用。只有确认转发成功，或确认源文件已不可获取时才清理源暂存。小附件在程序收到失败时才持久化，进程被强制中止会丢失尚在内存里的部分。暂存空间随数据目录一起保管。

微信收件、Gmail 发信、Gmail 收件与微信回信各在线程中工作。Gmail 发信线程启动时核对账号，并在空闲期间提前续期。

## Gmail 实时回信

在 Gmail OAuth 客户端所属的 Google Cloud 项目里创建主题、订阅和专用服务账号。下面的命令可在安装了 `gcloud` 且有项目管理权限的电脑上运行。将项目 ID 替换为自己的项目 ID，资源名称需与命令中的名称一致。

```sh
PROJECT=your-google-cloud-project-id
SUBSCRIBER="wechat-dots-reader@${PROJECT}.iam.gserviceaccount.com"
umask 077
mkdir -p "$HOME/.local/share/wechat-dots-bridge"
chmod 700 "$HOME/.local/share/wechat-dots-bridge"
cd "$HOME/.local/share/wechat-dots-bridge"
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
gcloud iam service-accounts keys create ./pubsub.json --iam-account="$SUBSCRIBER" --project="$PROJECT"
```

从生成密钥的电脑将文件复制到服务器。将示例服务器地址替换为自己的地址。

```sh
SERVER=user@server.example
ssh "$SERVER" 'umask 077; mkdir -p "$HOME/bridge-private" && chmod 700 "$HOME/bridge-private"'
scp "$HOME/.local/share/wechat-dots-bridge/pubsub.json" "$SERVER:bridge-private/"
```

在服务器上将密钥安装到服务的数据目录，然后重启服务。

```sh
sudo install -m 0600 -o wechat-dots-bridge -g wechat-dots-bridge \
  "$HOME/bridge-private/pubsub.json" /var/lib/wechat-dots-bridge/
sudo systemctl restart wechat-dots-bridge.service
sudo systemctl status wechat-dots-bridge.service
```

确认服务正常启动后，可以删除服务器暂存目录中的密钥副本并查看日志。

```sh
rm -- "$HOME/bridge-private/pubsub.json"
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
