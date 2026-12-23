# 蓝牙配网服务（CT-Prov/1）

NE302 通过蓝牙、按 CT-Prov/1 协议接收通讯配置：固件里是一个 GATT 服务端，由
NeoLinker 这类应用来下发 Wi-Fi、蜂窝、HaLow、以太网、MQTT 和 Webhook 的参数。
本页是固件侧的参考：窗口怎么开、客户端能做什么、与协议文档有哪些出入、怎么测试。

协议本身定义在 NeoLinker 仓库（`docs/ct-prov-protocol.md` 和
`docs/ct-config-schema.md`）。

**验证状态。** 下面的主机测试已通过；固件在网络接口全开时能编译，把蜂窝、HaLow 和
以太网都关掉再编一次也能通过。撰写本文时，用 NeoLinker 在真机上走通端到端流程还
没有完成。

## 源码结构

| 文件 | 职责 |
|------|------|
| `Custom/Services/BleProv/ct_prov_codec.c` | 分片层（协议第 5 节）：5 字节分片头的组包与切片 |
| `Custom/Services/BleProv/ct_prov_dispatch.c` | 信封层（第 6–12 节）：输入 JSON，输出应答或 `protocol.error` |
| `Custom/Services/BleProv/ble_prov_config.c` | 各操作：device.info、能力、扫描、config.set / config.get、校验与落盘 |
| `Custom/Services/BleProv/ble_prov_service.c` | 工作线程、配网窗口、应用线程、配对、`bleprov` 命令 |
| `Custom/Hal/Network/sl_rsi_ble/sl_rsi_ble_ctprov.c` | GATT 配置、广播数据、扫描响应和 META 的构造 |
| `Custom/Hal/Network/sl_rsi_ble/sl_rsi_ble_gatt.c` | 基于 WiseConnect SDK 的 GATT 服务端：权限、配对、加密、指示 |
| `Custom/Services/BleProv/host_tests/` | 主机侧单元测试 |

## 打开配网窗口

服务端只在配网窗口内广播，开窗口需要拿到设备本身：

- **双击拍照键**打开窗口，再双击一次关闭（调试命令行里是 `bleprov on` 和
  `bleprov off`）。窗口打开期间 LED 以 2 Hz 闪烁。
- 开机后立刻双击，最多等 10 秒让 Wi-Fi 芯片就绪。
- 窗口持续 **5 分钟**。有会话在进行时窗口保持打开；链路静默 5 分钟会被断开。
  不管连接怎么续，窗口最迟在双击后 **30 分钟** 结束。
- 会话中途掉线，会恢复广播 **60 秒宽限期**，让客户端重连。
- `config.set` 下发成功后，结束会话的那次断链会关闭窗口：设备从应用的扫描列表里
  消失。

`bleprov status` 打印窗口、状态、链路和已保存的配对数量。

## 客户端能做什么

| 特征 | 属性 | 访问 |
|------|------|------|
| C2D `7B1E0002-…` | Write | 仅加密链路 |
| D2C `7B1E0003-…` | Indicate | 仅加密链路 |
| META `7B1E0004-…` | Read | 开放：配对前即可读取版本、标志和名字 |

D2C 的客户端特征配置描述符也是开放的，客户端可以先订阅再配对。凡是会改动设备的
操作都需要加密链路。

操作有 `device.info.get`、`communication.capabilities.get`、
`communication.scan`、`config.set`、`config.get` 和 `session.close`。
应答 `session.close` 之后设备断开链路。能力报告的应答是
`communication.capabilities.result`，其余应答都是 `<操作>.result`。

声明哪些网络节，看设备实际有哪些模块，不看固件编译时开了哪些接口：
通讯服务在模块起来之后才把对应网络报告为可用
（`communication_get_available_modules()`），没有模块的网络不声明。`config.set`
按同一个判断收节：对能力报告里没有的节应答 `SECTION_NOT_SUPPORTED`，`comm.type`
只接受这台设备有的网络。`comm` 节只在可用网络达到两种时才声明；只有一种
网络时没有可选项。

模块要等初始化完成才算存在，开机后可能需要一段时间；通讯服务最多等 30 秒就
决定先连哪个网络。能力报告是每次请求现算的：模块起来之前的请求不会列出它，
之后的请求会。客户端如果一次连接只读一遍能力报告，这次会话里就不会提供
该模块。

请求的 JSON 嵌套不超过 8 层才会被解析，更深的请求以 `protocol.error`
（`INVALID_MESSAGE`）应答。协议本身只需要 3 层，黄金向量最深是 5 层。

## 需要知道的行为

**`config.set` 先校验、后落盘。** 请求里只要有任何一个节不合法，就什么都不会写。
应答报告已存储的节，以及它们是立即生效还是等下次联网时生效。设备在应答之后才在
自己的线程里应用配置；应用完成之前，`config.set` 和 `communication.scan` 都应答
`BUSY`。存下来的请求里带着密码，应用完就被清掉。

**`communication.scan` 是一次同步扫描**，约 10 秒，期间设备自己的热点和客户端
链路会暂停。一页 24 个网络，信号强的在前，每个 SSID 一条，隐藏网络不列。游标只在
当前连接内有效，用来续读同一份快照。

**设备名是 `NE302-` 加 6 位十六进制数**（广播 `model_code = 0x05`）。设备上存储的名字只有在已经是这个形式时
才会被广播，否则用设备 MAC 的后 6 位十六进制数生成。广播、扫描响应、META 和
`device.info` 用的是同一个名字。

**恢复出厂设置先停掉本服务**（并等待工作线程及正在执行的配置应用退出），再重置
`json_config_mgr`（以太网/PoE 配置也统一保存在其中）并清理历史残留的私有 NVS 键。
配对密钥保留（见下文）。

## 配对

配对方式是 Just Works 带绑定。采用传统配对是有意的：用 LE 安全连接的绑定时，
Windows 11 不会自行给重连的链路加密（Wi-Fi 芯片固件 2.17.6）。NVS 里最多记住 4 个
客户端，第 5 个配对时最旧的绑定被丢弃。

首次配对成功后，设备会在 5 秒后把链路断开一次。承载配对的那条链路是用临时密钥
加密的，设备不接受它访问受保护的特征，而 Windows 会一直沿用这条链路；客户端下一次
连接时就会改用保存的密钥加密。

`bleprov forget` 删除设备上保存的全部绑定。客户端那一侧的配对还在，所以每一端都要
自己删除（Windows 上：设置 → 蓝牙和其他设备），之后才能重新连接。

## 上限

| 项目 | 取值 |
|------|------|
| 逻辑包（一个请求或应答） | 4096 字节 |
| 请求的嵌套层数 | 8 层 |
| 单个特征值 | 240 字节 |
| 组片超时 | 3 秒，每 2 秒检查一次 |
| 排队的事件（HAL / 服务层） | 20 个 |
| 扫描分页 / 快照 | 最多 24 个网络（3500 B 预算）/ 64 个网络 |
| 保存的绑定 | 4 个 |
| 窗口最长 | 双击后 30 分钟 |

## 与协议文档的出入

以 NeoLinker 仓库里的文档和黄金向量为准。服务端在以下几点上不同：

1. **应用已存储配置期间应答 `BUSY`。** 状态机（第 14 节）允许设备在写入完成后立刻
   接受下一个 `config.set`；这里是在应答之后马上应用配置。
2. **`device.info.get.result`。** 文档写的是 `device.info.result`；本服务端和
   NE101、EK410 固件一样应答 `device.info.get.result`，NeoLinker 客户端要求的是
   这个。
3. **文本字段比规范上限少 1 字节**，因为它们要拷进各服务配置的定长缓冲：
   `mqtt.host`、`client_id`、`username`、`password`、`topic`、`webhook.url` 和
   `webhook.secret`。另有三个字段更短，缓冲属于别的服务：`wifi.ssid` 是 31 字节
   （规范 32），`cellular.apn` 是 31 字节（规范 64），`halow.ssid` 是 31（规范 32）。
4. **`mqtt.tls` 要求设备上有 CA 证书**（在网页端上传）；没有时请求以
   `INVALID_ARGUMENT` 被拒。
5. **`cellular.apn` 可以不填。**
6. **`config.get` 不返回密码类字段**，而不是打码。
7. **以太网节声明了静态 IP 字段**（`ip_mode`、`ip`、`gateway`、`netmask`），规范里
   这个节没有字段；`webhook.header` 没有声明。
8. **存储失败不回滚**已经写入的节。校验失败时什么都不写。
9. **恢复出厂设置保留配对密钥**，还留着绑定的主机重连时不必重新配对。

## 主机测试

```bash
make test-host          # 或者：Custom/Services/BleProv/host_tests/run.sh
COVERAGE=1 make test-host
```

脚本用主机编译器和地址、未定义行为两个消毒器编译分片、信封、GATT 和配置层的源码，
运行五个可执行文件。分片和信封两组用例由 NeoLinker 仓库的黄金向量驱动；
`ct_prov_vectors.h` 在那个仓库里用 `dart run bin/export_c.dart` 生成，提交到这里。
配置层跑两遍，对应两种构建：网络接口全开，以及仅 Wi-Fi。

`host_tests/stub/` 里的桩头文件在主机上顶替配置层用到的设备头文件。其中的缓冲区
大小和枚举值是抄过来的，真头文件改动时要同步。
