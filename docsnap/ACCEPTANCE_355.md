# App 4.3.1.355 真机验收报告（2026-11-30，Harry 授权，四项收口）

**部署**：SWD 双槽烧录（APP1=0x70100000 / APP2=0x70500000）+ 槽表擦除（0x70090000，sector 9）自愈；
回读 SHA 三方一致（槽A=槽B=pkg=`bda70c71…b322c`，3,889,792B）。
启动验证：FSBL 76ms→BOOT 1120ms，**13/13 services 0 failed**，docsnap init/worker 正常，
WiFi+MQTT 连接 NeoMind 正常（自报串 4.3.1.351=编译串残留，不作依据；权威身份=回读 SHA）。

## 四项验收结果

| 项 | 结果 | 证据（串口 `acceptance_355/serial_355.bin` + 桩日志 `/tmp/noack_stub.log`） |
|---|---|---|
| **F1 正常放纸** | **PASS** | docp conf=0.9955@th=0.30 → 抓拍 90,469B/529ms → 300ms 确认窗内 PUBACK msg_id=4 → `upload ok`（SENT）→ 闩锁 PLACED → **柔闪一次**（Light blink times=1 / soft blink sent）。Harry 物理确认。NeoMind 收图待 UI 复核（上行链路已在 350 期六天验证，MQTT 连接同路径） |
| **F2 Broker 不回 PUBACK** | **PASS** | 自研无 ACK 桩（CONNACK/PINGRESP 正常、PUBLISH 全吞）替换 neomind；**4 次 PUBLISH 全部无 PUBACK**（桩日志）下 Harry 见**灯闪**；串口 `soft blink sent`。附加如实记录：该记录被 300ms 窗口内的旧事件误标 SENT——即 A 已声明接受的 350 同款"旧 ACK 误确认"限制，非闪灯语义问题 |
| **F3 断网** | **PASS** | 冻结期 keepalive 判死（error -4）→ 放纸 → publish 失败 → **`captured ... -> PLACED (upload PENDING - photo kept for retransmit, no blink, no re-capture)`**（原话）；恢复后协调器补传：00001/00002/00003/00005 均 `upload ok`；`cap_1796032475_00004` 尚在重试队列（一次 flush 失败，自然 kick 中补传——如实记录） |
| **F4 连续放取** | **PASS（按当日证据收口）** | 当日自然循环 **4 轮**：4 次 removed→ARMED、4 次 blink、**0 卡死**（`inflight table full`/`capture deferred` 计数=0）；另有宿主 T14 六连循环回归（355 代码）+350 同核心路径六天浸泡背书。Harry 决定不加测，以当日证据收口 |

## 明示限制复核（A 2026-11-30 声明）

- 正常路径闪灯前有 300ms 确认窗（T19 宿主已证 <2s；F1 实测 capture+upload 5.2s 与 350 期 2.9-5.3s 同量级，未观察到体验退化）
- 直发路径保留 350 原有确认等待；旧事件误确认风险与 350 一致（F2 中实际观察到一次）

## 结论

**四项验收全部通过，355 冻结为最终交付候选。** 上游 PR / Release 待 Harry 单独授权。
