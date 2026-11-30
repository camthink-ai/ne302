# 一次性提交报告：App 4.3.1.355（撤销需求扩张，恢复发即闪；350→354 完整差异审计）

日期：2026-11-30。分支：`feat/ne302-docsnap-neomind`（fork `harryhua-ai/ne301`）。
本轮增量：`aac5422d`（生产代码精简+语义恢复）/ `151ec0ce`（测试重建）/ 本报告+文档同步。
按 A 最终纠偏指令执行：以 350 为可信行为基线审计 351-354 全部增量，移除为"PUBACK 闪灯前置"
这一未经授权需求扩张引入的机制，恢复简单、可靠、可交付方案。

## 1. 产品语义（最终，DESIGN rev H）

- **闪灯**：当前照片 MQTT publish 接口返回成功即闪一次。不等待 Broker PUBACK，不等待 NeoMind ACK。
- **可靠上传**：现有 Upload Coordinator 独立负责持久化、PUBACK 记账（SENT）、失败补传——保持 350
  生产验证形态，未为闪灯做任何修改。
- **防重复抓拍**：docsnap 闩锁独立负责，不依赖任何 ACK。
- 三态结果保留为**最小信息管道**（仅承载"这轮照片是否幸存+是否已发布"，供闩锁/闪灯判定）：
  `UCC_OUTCOME_PUBLISHED`（发布成功→闩+闪）/ `PENDING`（已持久化未发布→闩+不闪+协调器补传）/
  `LOST`（未持久化未发布→不闩+不闪+下轮重试）。

## 2. 350→354 差异审计与处置（逐项）

| 变更（来源版本） | 处置 | 理由 |
|---|---|---|
| `puback_match.{c,h}` 单元 + 三处接线（352/353） | **删除**（含 Makefile 项与单测文件） | 为"PUBACK 匹配闪灯"扩张引入；协调器确认恢复 350 事件等待语义 |
| `mqtt_service_requeue_acked_msg_id` + ACK 归属纪律文档（353/354） | **删除** | 同上；350 共享 ACK 队列原有行为恢复 |
| 退避/有界重试/flush_requeue_unmatched/窗口 requeue（353/354） | **删除**，窗口与串行 flush 恢复 350 原代码 | 同上；requeue 移除后 A 指出的"无限等待"结构上不可能复现（每次 pop 都是消费） |
| 350 QoS≥1 发布钳制（350） | **保留** | 已真机验证的缺陷修复 |
| 351 QoS 确认侧闭合（删 qos==0 假成功捷径 + 分块钳制） | **保留** | 独立评估：恢复"记录 SENT=Broker 真实确认"的契约，属缺陷修复非重构 |
| 347-350 已验证缺陷修复（护栏/协作停止/consumed/闩锁等） | **保留** | 指令明确保留 |
| 三态结果机制 | **保留最小形态**：`int *outcome` + `upload_outcome` 字段 + LOST 清 id；语义改为 publish 基（`CONFIRMED`→`PUBLISHED` 更名）；前景确认窗口 300ms（`UPLOAD_CONFIRM_QUICK_MS`），PUBACK 慢/丢不可能延迟或抑制闪灯 | 仅保留防重复抓拍+正确闪灯所需最小信息；复用现有管道，无新增框架 |
| 四处直发路径 outcome 映射（354 P0-01） | **保留**（语义改 PUBLISHED） | 直发不落盘路径的结果可见性，维持非 Docsnap 返回值契约 |
| INSTANT 返回值契约 | **恢复 350**：已持久化即返回 `AICAM_OK`（"已受理待补传"），三态语义全在 outcome | A 本轮裁决 |
| 真实 flush 回归入口 `upload_coordinator_flush_once()`（354） | **保留**（5 行薄包装） | A 要求真实调用链测试的合法入口；后台任务驱动方式不变 |
| 双 pp 链接必需源文件 / 文档 / 测试基建 | **保留** | 指令明确 |
| 时序核查（A 特别要求） | 已核：闪灯信息在 `upload_one_record`/`direct_publish_capture` 内**publish rc≥0 之后、任何 PUBACK 等待之前**置位（`published_now`），T19 以假时钟证明全链 <2s 返回 | 闪灯不被同步等待间接延迟 |

## 3. 验收矩阵覆盖（真实调用链，全部 ALL PASS）

| 场景 | 闪灯 | 锁定 | 验证 |
|---|---|---|---|
| publish 成功，PUBACK 未到 | 一次 | 是 | **T19**（真实协调器）：outcome=PUBLISHED + <2s 返回 + 记录 PENDING |
| publish 成功，PUBACK 最终超时 | 不额外闪 | 是 | T19（记录保持 PENDING 不标 SENT）+ **T28**（后续 flush 独立送达 SENT） |
| 发布失败，照片已持久保存 | 否 | 是 | T15（docsnap）/ T23 等 |
| 后台补传成功 | 否 | 不变 | **T28**（真实 `do_flush_pass` → SENT，无 docsnap 参与） |
| 抓拍失败或未保存未发布 | 否 | 否 | T16/T16b（LOST 不闩）+ T20（LOST） |
| 文档未移走 | 不重闪 | 不重拍 | T14/T15（闩锁回归） |
| 移走重放 | 新一轮 | 重触发 | T14（六连放置）/T15 恢复段 |
| 无关 ACK 下后台能退出+照片保留 | — | — | **T26/T27**（真实 `do_flush_pass`，有界退出+保留断言） |

测试套件：docsnap T1-T16b（真实 docsnap_service.c）+ 协调器 T18-T28（**真实 upload_coordinator.c**，
含真实 `do_flush_pass()` 回归）。原 puback 单测随单元删除。

## 4. 制件

- 版本 **4.3.1.355**；`build/ne302_App_signed_v4.3.1.355_pkg.bin`（3,889,792 B），
  SHA256 `bda70c7183c02550328969d61ceaf96f643d2784ecabcdf0f253100d938b322c`。
- 干净构建：工具链 ArmGNU 15.2.rel1 + stedgeai 4.0.1；源码=本提交树 git archive。
- 文档：DESIGN **rev H**、ACCEPTANCE（rev H 口径）、DELIVERY、英文 PR 冻结稿——已清除 PUBACK
  闪灯前置的全部表述。

## 5. 边界与权限

- 冻结项全部未触碰（模型/预处理/阈值/720p/4MP/内存根因/护栏/分块确认）。
- 烧录、OTA、上游 PR、Release：**HOLD**。设备保持 350 运行，无中间部署。


## 8. A 审核结论（2026-11-30）与偏差声明

A 独立核查 `d3ab68a9`/`aac5422d`：六项 PASS（撤销 PUBACK 前置/删除 ACK 匹配与重入队/解耦/返回值契约/冻结项/回归测试）。**唯一偏差（A 如实指出，B 接受）**："PUBACK 不可能延迟闪灯"表述不准确——正常路径仍同步等待最多 300ms 确认窗后闪灯，直发路径保留原较长等待；恢复原确认机制存在旧 ACK 误确认风险、缩短窗口可能增加重传。**PUBACK 已不是闪灯条件，但构成有界延迟。**
处置（遵 A 建议）：不为此启动新代码轮，作为**明示交付限制**落入 DESIGN rev H / ACCEPTANCE / DELIVERY / PR 稿，由真机验收判断实际体验。
**最终收口**：冻结 355 为最终验收候选；真机验收仅四项（F1 正常放纸 / F2 Broker 不回 PUBACK 仍闪 / F3 断网保存补传 / F4 连续放取六次）；不重复浸泡。Harry 已授权真机验收；上游 PR/Release 待验收通过后单独授权。
