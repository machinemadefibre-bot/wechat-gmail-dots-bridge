# 微信与 Dotmail 桥接 C 版

Linux 上的常驻进程，转发微信私聊和 Dots 邮件中的文字与附件。微信回信保留 Dots 的正文，邮件模板署名和历史引用由程序剥离。数据库记录去重和投递进度。

构建需要 C11 编译器、Make、pkg-config，以及 libcurl、SQLite、OpenSSL、json-c、libxml2 和 libEtPan 开发包。在 Ubuntu 上可用 `build-essential pkg-config libcurl4-openssl-dev libsqlite3-dev libssl-dev libjson-c-dev libxml2-dev libetpan-dev`。

```sh
make
./build/wechat-dots-bridge --data-dir /path/to/bridge-data
```

数据目录使用 Python 版首次授权生成的 `gmail.json`、`wechat.json` 和 SQLite 数据库。切换运行器时先停止原进程，让新的运行器接续同一个数据目录。

每个文件方向共享 1,000,000 字节缓存。尺寸已知的小附件优先用这块内存。大附件、尺寸未知的附件或缓存不足时，文件数据按块写入数据目录里的私有暂存目录。正文在 2,048 字节热缓冲之外仍在内存里扩容。

首次收信已经取得较大的内嵌附件时，程序直接用该副本完成本地暂存。中断后，下次从源重新读取并逐块核对已保存的前缀。完整暂存可以直接重用。只有确认转发成功，或确认源文件已不可获取时才清理源暂存。小附件在程序收到失败时才持久化，进程被强制中止会丢失尚在内存里的部分。暂存空间随数据目录一起保管。

微信收件、Gmail 发信、Gmail 收件与微信回信各在线程中工作。Gmail 发信线程启动时核对账号，并在空闲期间按 OAuth 到期时间提前续期。Gmail 平时每八秒查新邮件，确认发信时立即查一次，随后两分钟内每两秒检查。可信的本机通知进程可通过 `SIGUSR1` 触发即时检查。

微信使用腾讯 iLink 长轮询。Gmail 使用授权邮箱的 Gmail API。 [腾讯 iLink 协议](https://github.com/Tencent/openclaw-weixin/blob/main/docs/protocol.md) · [Gmail API](https://developers.google.com/workspace/gmail/api/reference/rest)

## 微信 C 组件

`make ilink` 生成 `build/libwechat-ilink.a`。桥接程序直接调用同一组件。其他 C 程序可以包含 `wechat_ilink.h` 并链接静态组件与 libcurl、OpenSSL libcrypto、json-c。

```sh
cc $(pkg-config --cflags libcurl libcrypto json-c) -I. main.c \
  build/libwechat-ilink.a $(pkg-config --libs libcurl libcrypto json-c) -o my-wechat-client
```

应用在启动工作线程前调用 `curl_global_init`，在线程退出并关闭组件后调用 `curl_global_cleanup`。一个组件句柄一次由一个线程使用。组件接受已授权配置，也可获取二维码和检查配对状态。调用者负责显示二维码和保存确认后的授权配置。

方法返回 `0` 表示成功。输出参数先置零，调用者用 `json_object_put`、`attachment_clear` 或 `bytes_clear` 释放返回的数据。账号和 Bot 标识等字符串在对应句柄关闭前有效。轮询返回服务端游标和消息，应用自行保存游标并选择要处理的消息。
