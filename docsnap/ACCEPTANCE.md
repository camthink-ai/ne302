# Docsnap 验收手册——交付候选 App 355 待授权烧录，验收证据汇总（rev H 口径：publish 成功即闪；设备现运行 350）

> rev H 语义（A 2026-11-30 最终裁决）：闪灯=当前照片 MQTT publish 接口返回成功即闪一次，不等待 Broker PUBACK、不等待 NeoMind ACK；可靠上传（持久化/确认/补传）由上传协调器独立负责；防重复抓拍由 docsnap 闩锁独立负责；补传不闪灯。

日期：2026-11-30　候选：App **4.3.1.350** = `7e3344c4745235b2bebb5a04aa31bdc397774d1cea43e8b09951a3d4ccffa0e7`（SWD 双槽部署运行中）
设备：NE302（Web 凭据见密码管理器，勿入库；MAC `04:ec:a9:20:00:6c` → MQTT 主题 id **`20006C`**；IP 由 DHCP 分配，以 `wl2 ip:` 串口日志为准）

## 0. 部署形态（SWD 双槽烧录，标准流程）

1. BOOT 开关拨 **ON** → 设备断电重启（进 bootrom；运行态核 SWD 连不上是常态）
2. 双槽烧录（APP1=0x70100000、APP2=0x70500000）+ 擦槽表（0x70090000，扇区 [9 9]）→ 启动时从槽 A 镜像头自愈重建槽表
3. 全量回读 SHA256 对比本地 pkg（**回读尺寸 = pkg 文件实际字节数** = 固件数据+1024B 包尾）
4. BOOT 拨回 **OFF** → 断电重启 → 串口 `show_slot` 看重建表（版本取自镜像头=权威）
5. 判启动：`docsnap: init ok` + `MQTT connection successful` + `docp:` 推理日志

> 注意：固件内编译版本串（`software_version`）恒为 4.3.1.<git 提交数>，永不作运行版本依据。

## 1. 交付证据汇总（2026-11-24 ~ 11-30 实测，全部有串口/broker 原始记录）

| 验收项 | 证据 | 结果 |
|---|---|---|
| 文档检测→自动抓拍 | 串口 `docp: conf` → `firing capture` → `captured id=… -> PLACED` | **PASS**（浸泡 397 次） |
| 发送成功→柔闪一次 | `soft blink sent` + Harry 多次物理确认；单次全程 2.9–5.3s | **PASS**（397/397 与抓拍 1:1） |
| 连续放取不卡死 | 349 部署后 7 轮放取=7 拍 7 闪 0 卡死（超 4 张死边界）；6 天浸泡 0 卡死 | **PASS** |
| QoS1 发布 + 配置持久化 | 三重启场景（软件 restart/物理断电/烧录前后）NVS `mqtt_q_rpt`=1 存活；45 次 PUBACK(event7) | **PASS**（350 另加发布路径 QoS≥1 钳制兜底） |
| NeoMind 实际存储 | 照片直达 neomind 内嵌 broker（mosquitto 已移除，具体 bind 优先陷阱见 DESIGN §5）；Harry 于 NeoMind UI 确认入库（image_id 000040/41） | **PASS** |
| 断网重传恢复 | 12:27 协调器自动补传积压 31 条=31/31 成功；MQTT 断连 10s 自动重连（13:51:54→13:52:04） | **PASS**（生产实证） |
| 抓拍分辨率 | MQTT 报文 metadata：1280×720 JPEG q60；**Harry 2026-11-30 拍板：720p=正式交付规格，4MP 另立项**（面单可辨认性以 NeoMind 已入库照片实物为准） | **PASS（720p=交付规格）** |
| 越界写者看护 | 护栏只校验 magic（handle 失效→拒操作+取证）；**锁字段被写坏而 magic 完好时仍可原样 HardFault——护栏是缓解不是拦截保证**。CORRUPT 日志 6 天零事件（唯一一次=11-24 16:08 已定因的 347 deinit 顺序自伤，348 修复） | **留观正常（缓解，非保证）** |
| 制件可追溯 | 从 b70c68f4+分支同名+工作区差异重建 350：与运行制件 **3,888,896B 中仅 464B 不同，全部=构建时间戳（__TIME__×2+打包头时间）及其签名/CRC 后果+中断向量表内 1 字节指针 LSB**；OTA 头/向量表/代码/字符串逐字节一致。曾发现的真缺口=pp 两个源文件未入库（链接必需），已补提交 | **PASS（源码↔制件对应已证明）** |
| 失败路径不误报 | JPEG -5 失败：无闪灯、无卡死、下次检出重试 | **PASS** |

## 2. T1–T5 状态（原验收线 → 现口径）

- **T1 功能端到端**：闩锁/负向 ack/移走重装已在浸泡+349 部署验证中覆盖（ack 语义已变更：ack 只回收+去重，不再驱动闪灯——负向 ack 测试判据相应改为"无额外闪灯+正确拒绝日志"）。
- **T2 真实空白纸**：仍建议在五场景采集时执行（blankpaper_baseline 七步规程不变）。
- **T3 高清字迹**：**720p=正式交付规格（Harry 11-30 拍板）**；判据=NeoMind 已入库照片字迹可辨认（实物在库可查）。4MP 另立项，非本次交付门槛。
- **T4 断网/重启恢复**：生产实证已覆盖（31/31 补传+断连重连）；主动受控断网测试可选（SIGSTOP broker → 放纸 → 无闪灯 PENDING → SIGCONT → 补传，无需重启 NeoMind）。
- **T5 真实 NeoMind**：**已达成**（照片直达 NeoMind broker + UI 确认入库）。photo_ack 规则未配置——publish 成功即闪语义下非缺口（DESIGN §3）。
- **355 宿主回归（真实调用链）**：`test_coord_outcome_host.c` 编译真实 `upload_coordinator.c`——T18 确认→PUBLISHED/SENT；**T19 PUBACK 永不到达→outcome=PUBLISHED（闪灯照常）+ <2s 快返回 + 记录保留 PENDING**；T28 无确认记录经后续 flush 独立送达 SENT；T26/T27 真实 `do_flush_pass()` 无关 ACK 下有界退出+未确认照片保留；T20/T21/T24/T25 直发路径三态双向。docsnap 套件 T1-T16b 三态消费（T15 发布失败不闪/T16 相机失败重试/T16b LOST 不闩）。

## 3. 运维要点（排障顺序）

1. **连不上设备**：先 `wl2 ip:` 查当前 IP（DHCP 会变）；设备无线侧↔Mac 无线侧可能被路由器 AP 隔离——设备→Mac 有线口方向通常可达（MQTT 即走此路）。
2. **MQTT 连不上**：确认 broker 端口归属（neomind 内嵌 broker 独占 1883；mosquitto 并存会被"具体 bind 优先"抢走流量）；`MQTT error -4` 循环=broker 不可达/无应答。
3. **qos 被改回 0**：web 页全量表单保存陷阱（DESIGN §3）；350 已钳制图片路径，不影响交付语义，但仍建议刷新页面核对。
4. **设备失联/死机**：SWD 救砖标准流程见 §0（死核必须 BOOT ON+断电才能连）；版本判断只看槽表/镜像头，不看自报串。
5. 串口监听判活看**日志文件 mtime/大小增长**，不能只看进程存在；serial_cmd 须开与长监听相同的设备节点（都用 cu）。

## 4. 事故边界（已内置的自动保护）

- INT8 三败→自动回 AI_2 FP32；App 三败→回上一 APP 槽；BOOT 拨码物理兜底
- 回退制件留档：337 rebuilt=`2b6ca0be…`、338=`cdaeafc2…`、345=`108c71e1…`、346=`3028cc1e…`、348=`93169d9d…`、349=`17862ea1…`（build/artifacts_docpresence/ 及 build/）
- 设备密码已更换（Harry 前置执行）；本仓库文档零凭据
