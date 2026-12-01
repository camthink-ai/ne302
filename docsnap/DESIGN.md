# Docsnap 集成设计——NE302 文档触发拍照 → 发送成功柔闪 → NeoMind 上传

日期：2026-11-30　**rev H（唯一权威说明；以代码为准。旧 rev A–G 相关段落作废）。rev H 变更：A 撤销"PUBACK 匹配"需求扩张——闪灯=publish 接口返回成功即闪（不等 PUBACK/ACK），可靠上传、防重复抓拍、闪灯三职责解耦；351-354 为该扩张引入的机制（puback_match、requeue/退避、ACK 归属管理）全部移除，恢复 350 已验证形态。**

**产品语义变更（Harry 2026-11-24 拍板，本 rev 追记）**：灯光反馈 = **照片成功发送即闪一次，不等 NeoMind 回执**。原定义"闪 = NeoMind 确认收到"作废。变更动机：发送成功即对用户有效的即时反馈；NeoMind 回执依赖规则配置，且回执不到时旧语义会让在途槽永久占位（见 §2 卡死缺陷）。

部署基线：**App 4.3.1.351**（350+QoS 确认侧闭合；350 交付版有 6 天浸泡：397 拍/397 闪/0 卡死/0 护栏事件）。分支 `feat/ne302-docsnap-neomind`（fork `harryhua-ai/ne301`），351 提交=`7602388e`（347→348→349→350→351 血缘）。

## 1. 复用面

| 能力 | 实现 | 用法 |
|---|---|---|
| 高清拍照 | `system_service_capture_request()`（并发守卫+OTA 忙拒；pipe1 现帧硬件 JPEG；与 AI pipe2 并行） | 直接调用；**实跑分辨率 = pipe1 运行值（当前 1280×720@q60）**——4MP 抓拍路径未打通（`/device/camera/config` 的 2688×1520 是拍照配置非实况流），如实记录 |
| 持久待传 | `upload_coordinator`：meta JSON 含 image_id+trigger，PENDING→SENT、retry、后台 flush | 拍照即入队；重试/断网保留全由协调器负责（实测：31 条积压自动补传 31/31 成功） |
| MQTT 图片 | metadata(image_id=cam01_<unix>_<seq>)+device_info+ai_result+base64 | image_id = 去重键（ack 匹配）；**发布 QoS 在三个图片发布路径硬钳制 ≥1**（350，见 §5） |
| 下行命令 | `down/control` 主题+解析器 | 新命令 `photo_ack`（角色见 §3） |
| 灯光 | 补光灯 TIM3 PWM | duty 20%（≥15% 起辉）×250ms；**恢复只走 set_brightness，零持久写** |
| 检测信号 | ai_telemetry 回调（AI 节点唯一槽）头部 docsnap 通知 | document 类名门控；独立于 telemetry 开关 |

## 2. 状态机（rev H：publish 成功即闪 + 槽位发布即回收）

```
   ONE valid detection           photo_ack（仅回收+去重，不闪灯）
   ARMED ────────────────► PLACED ──────────────────────► （placement 关闭）
     ▲  失败→闩锁不开         │ absent×3（纸移走）              │ absent×3
     └──────────────────── ARMED ◄──────────────────────────┘
```

- **触发**：单次有效正检出立即拍；重复检出由 placement 闩锁+拍照并发守卫防重。
- **闩锁与闪灯（rev H 三态）**：docsnap 直接消费 `capture_request` 响应的 `upload_outcome`
  （UCC_OUTCOME_*，协调器逐字回传）——**PUBLISHED**（publish 接口返回成功）=开闩+槽 consumed+柔闪一次；
  **PENDING**（照片已持久化但发布失败/未确认）=开闩+不闪（同一摆放绝不重拍），协调器补传；
  **LOST**（未持久化且未发布）=不开闩+不闪+下次检出重试。**闪灯不等待 PUBACK 到达、不依赖任何 ACK**（PUBACK 是否到达不再是闪灯条件）——
  前景确认窗口 300ms（UPLOAD_CONFIRM_QUICK_MS）：闪灯在窗口结束后执行，正常路径最多被延迟 300ms
  （**明示交付限制**，A 2026-11-30 审核裁决：不再为此启动新代码轮，由真机验收判断体验）；
  直发路径（无存储/满盘/计数上限）保留 350 原有确认等待（同为明示限制）。
  PUBACK 慢/丢只影响协调器内部 SENT 记账与补传（窗口缩短会相应增加重传次数）；
  确认机制恢复 350 形态后，旧 ACK 误确认风险与 350 一致（如实声明）。协调器对记录的确认/补传机制保持 350 生产验证形态（分块路径维持事件等待）。
- **槽位生命周期（349 修复）**：capture_request 为 fast-fail——返回 OK 即发布路径已走通，**槽位立即置 consumed**（不存在"等 ack 才释放"）。晚到 ack 只做去重（duplicate 日志）。**这消除了旧卡死缺陷**："ack 不到→4 槽占满→永久拒绝新抓拍，无超时机制"——该设计缺陷在旧语义下存在（348 及之前 consumed=FALSE），349 起结构性消除；"ack 超时"课题随之失去触发面，仅作历史记录。
- **重启恢复**：协调器 `trigger_str()` 映射 `AI_DOC→"ai_doc"`；播种在 docsnap init 期执行（优先级 12：协调器 init 11 → docsnap init 12 → 协调器 start 11）；先筛选后限额（页 8、上限 32 条，只取 ai_doc）。**播种槽位同样置 consumed**（历史照片已闪过或永不闪——协调器重试不经过 docsnap），历史记录不可能再占位。SENT 不补闪——已知限制（如实）。
- **已修复的固件缺陷链（347–350）**：见 §5。

## 3. ACK 契约与 QoS（rev H：ack 仅回收+去重；闪灯与 PUBACK 完全解耦）

- `{"cmd":"photo_ack","image_id":"cam01_<unix>_<seq>"}` 于 `ne302/<mac>/down/control`；**image_id 必填**：无 id/未知 id/重复 id 一律拒绝（日志区分 duplicate 与 unknown）。
- **id 跨重启唯一**：持久单调计数器 `mqtt_image_seq`——Hal NVS 原始返回码区分：键不存在（-ENOENT）=首次自举为 1；**读取故障（其他负值）=拒绝发 ID**；写失败=报错返回空 id。两种失败下抓拍均在入队前中止（闩锁不开），绝不以"成功"发出无法保证唯一的 ID。
- **ACK 邮箱**：8 槽 FIFO + 同 id 入队去重 + 满队优先（已跟踪 ACK 驱逐未跟踪收容）+ start 保留未处理队列。ack 不再驱动闪灯；其价值 = 邮箱回收 + 幂等去重。
- **QoS 语义**：`data_report_qos` 是用户可配置项；**图片/元数据上传路径发布 QoS 硬钳制 ≥1（350）**——即使 web 误把配置存回 0，照片发布仍走 QoS1（PUBACK 背书）。已知陷阱（运维须知）：**mqtt web 页每次保存/连接按钮都会全量提交表单状态**——用旧页面保存会把新改的 qos 静默写回旧值；改 qos 后刷新页面再核对 GET 结果。
- 生产 NeoMind 路径：图片落盘成功→URL metric→规则引擎→（可选）data-push 发 ack。本部署未配置 ack 规则（ack 流量 0）——发即闪语义下不构成功能缺口。

## 4. 灯光（rev G）

duty 20%/250ms 单次；save→override→blink→settle 400ms→`set_brightness(saved)` 运行时恢复；不破坏补光状态；不用 PG9 指示灯。**触发时机 = 发布成功（capture_request OK）即闪**；发送失败不闪（断网不误报成功）；补传成功不闪（补传不经过 docsnap，如实记录）。

## 5. 提交纯度与固件缺陷修复史（347–350）

- **保留的运行依赖**：DocPresence FP32 触发链（pp_doc_presence/nn.c f32 转换/曝光归一化 video_ai_node——实况检出实测依赖）、`nn_get_model_output_buffer`（上游已有）；INT8 实验（339/340）与纯取证代码已剥离。
- **缺陷修复血缘（四提交）**：
  1. `9b3a8db8`（347）：ms_network_t magic 护栏——外部越界写者曾写坏 slab 池锁字段致两次 HardFatal（写者未定罪），护栏把 handle 失效时的崩溃转为拒操作+取证日志；连接任务 exit_ack 铺垫。**护栏边界（如实）**：仅校验 magic 字段——若越界写把锁句柄写坏而 magic 保持完好，仍可发生原 HardFault；6 天零事件是运行证据，不构成"必然拦截"的承诺。
  2. `ba9ca872`（348）：协作式停止（2s 等退出+必 terminate 回收线程对象——osThreadExit 单独退出会占死静态栈致 osThreadNew 永久失败）；deinit 顺序修复（先 close 后清 magic，347 曾自伤致 CORRUPT 日志+fd 泄漏）；发即闪。
  3. `4585d138`（349）：发布即 consumed（消除 inflight 卡死）；播种 consumed；%lu 日志修复；宿主测试重写+T14 卡死回归（6 次放取=6 拍 6 闪）。
  4. `2a9e8015`（350）：图片发布 QoS≥1 钳制（三路径）。
- **MQTT broker 拓扑陷阱（运维须知）**：同一主机上 mosquitto（绑具体 IP）与 neomind 内嵌 broker（绑 *:1883）并存时，**具体 bind 优先**——设备发往该 IP:1883 的照片进 mosquitto，到不了 NeoMind。解法已实施：停 mosquitto，让 neomind 独占 1883。

## 6. 验收映射（A 七场景，rev G 口径）

放入→拍一张（§2）；传输正常→NeoMind 收图可核对（PUBACK+落盘可见）；**publish 接口返回成功→柔闪一次（不等 PUBACK/ACK，355 rev H）**（§4）；文档不动→不重拍（闩锁）；失败/断网→保留待重传不误报（协调器+无闪灯+补传不闪）；移走重放→新轮次（absent×3）；NeoMind 后续处理失败不影响已完成的传输（ack 仅回收+去重）。

## 7. 如实声明

①触发阈值=运行阈值（0.30）；模型决策面对摆位敏感（混沌盆地，11-24 调查归档于 docdetect 证据目录），部署基线=4/6、4/10 @0.30。②响应秒级：检出→闪灯全程实测 2.9–5.3s。③抓拍实跑 720p（§1）；**Harry 2026-11-30 拍板：720p（1280×720）=正式交付规格**，4MP（2688×1520）路径后续另立项，不作本次交付门槛。④SENT 不补闪、补传成功不闪。⑤图片发布 QoS 钳制 ≥1（350）；通用 report 主题 QoS 仍随配置；上传模式禁止 LOCAL_ONLY/METADATA_ONLY（degraded 门控+ERROR 日志）。⑥NeoMind 侧 photo_ack 规则未配置（本部署 ack 流量为 0）——发即闪语义下不构成功能缺口，ack 通道保持可用。⑦越界写者未定罪：magic 护栏只覆盖 handle 失效（magic 被破坏）情形，锁字段被写坏而 magic 完好时仍可能原样 HardFault——护栏是拒操作+取证的缓解，不是拦截保证；6 天零事件为运行观察值。若再现会有 CORRUPT 日志+精确时间窗。⑧QoS 发布与确认已闭合（351）：`wait_for_event`/`get_acked_msg_id` 的 qos==0 假成功捷径已删（发布钳 1 后 PUBACK 事件必然真实触发），分块数据块与头同用钳制值。
