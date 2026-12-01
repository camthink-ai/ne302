# 一次性提交报告：App 4.3.1.354（最终整改边界四项全部闭合）

日期：2026-11-30。分支：`feat/ne302-docsnap-neomind`（fork `harryhua-ai/ne301`）。
以 353（`ce7cfc3f`）为基线的本轮增量：`cc0c2e23`（生产代码）+ `ed10ec23`（测试与桩）+ 本报告。
按本轮整改边界执行：四项生产代码修改 + 两项交付工作，无范围扩张。

## 1. P0-01 协调器三态返回值补齐（四处遗漏的直发路径）

`upload_coordinator_enqueue_capture` 的四个直发出口全部映射 `*outcome`（此前只有 persist 失败回退那
一处映射）：
1. INSTANT + storage=NONE（无持久化直发）；
2. storage-full + STOP 快路径；
3. FLASH 计数上限 + WRAP 清理失败回退；
4. FLASH 计数上限 + STOP 拒绝回退。

映射规则：直发成功 → `UCC_OUTCOME_CONFIRMED`；失败 → `UCC_OUTCOME_LOST`（这四条路径都不落盘，
失败即"既未持久化也未送达"）。宿主测试 T24（storage NONE 双向）、T25（计数上限 STOP 直发确认）
经真实协调器代码验证。

## 2. P0-02 Docsnap 直接消费三态结果

- `system_capture_response_t` 新增 `int upload_outcome`（UCC_OUTCOME_*，system_service.h 带契约注释）。
- `system_service_capture_request` 入口防御性初始化响应（无照片/无幸存），文件作用域
  `g_system_last_capture_outcome` 每轮复位 LOST、由实际处理照片的上传路径写入（协调器分支逐字传递
  `coord_outcome`；单抓拍守卫保证无竞争）。
- `docsnap_fire_capture` 重写为 switch(resp.upload_outcome)：
  - LOST → 不闩、不闪、下轮检出重试（防御性：正常路径 id 已被上游清空）；
  - PENDING → 闩、槽 consumed、不闪（协调器补传）；
  - CONFIRMED → 闩、槽 consumed、发即闪一次。
  不再依据 `(image_id != empty) + (result == AICAM_OK)` 推断。测试 T16b：id 返回但 outcome=LOST
  → 零闪灯、闩未开、同摆位重抓；其后确认轮恰闪一次。T15/T16 语义不变 ALL PASS。

## 3. P0-03 PUBACK 等待忙循环修复

`puback_match_keep` 新增 `sleep_ms` 注入回调：
- 不匹配 id 归还成功后 `sleep_ms(PUBACK_RESCAN_BACKOFF_MS=20)` 再扫——两个扫描器交替而不是紧循环
  互抢同一 id（前台抓拍 vs 后台补传）；
- 归还失败（队列瞬满）按 `PUBACK_REQUEUE_RETRIES=3` 有界重试，重试间退避——等待永远有界，不持续
  占用 CPU，也不永久持有他人 ack。
固件接线：`uc_rescan_backoff_ms`（osDelay）；单图适用边界在 upload_coordinator.h / direct_publish /
mqtt_service.h 明文注明（分块路径保持既有事件等待，不在本轮改造范围）。
测试：T17f 断言退避恰一次且 slice=20ms；T17g 两次不匹配各退避一次；T17j 归还失败恰 3 次重试；
T22（真实协调器）断言不匹配后 `harness_delay_calls >= 1`（忙循环回归守卫）。

## 4. P0-04 PUBACK 归属统一管理

所有权纪律在**全部**共享 ACK 队列消费者落地（"弹一枚：是自己的才收，不是自己的归还+退避"）：
- flush 串行回退路径：`puback_match_wait`（丢弃式）→ `puback_match_keep`（归还式）；
- flush 滑窗路径（`do_flush_pass`）：弹出 ack 不在在飞窗口集合时，原实现静默丢弃 → 改
  `flush_requeue_unmatched()`：`mqtt_service_requeue_acked_msg_id` 归还 + 20ms 退避（主等待阶段与
  预算耗尽的有界排水阶段同样处理）；
- 既有归还方（upload_one_record、direct_publish_capture、system_service Step6）全部接入退避。
效果：前台抓拍与后台补传不再互相抢占或丢弃对方确认；所有权从不转移。测试 T22b：两个归属者的
ack 交错（31 外/130 我/32 外），真实协调器确认 130 后 31、32 原样可被其属主弹出。

## 5. T-01 最终回归（三套宿主 ALL PASS）

| 套件 | 覆盖 |
|---|---|
| `test_docsnap_host.c` T1-T16b | 三态消费（T15 上传失败/T16 相机失败/T16b LOST 不闩）、闩锁、ACK 规则、播种、T14 无卡死回归 |
| `test_puback_match_host.c` T17a-j | 精确/陈旧/超时/非法/keep 归还/多次保留/无退避钩子/有界重试 |
| `test_coord_outcome_host.c` T18-T25 | **真实 upload_coordinator.c**：T18 确认→SENT；T19 无 ACK→PENDING 保留；T20 双败→LOST；T21 满盘直发→CONFIRMED；T22/22b 错误+交错 ACK 归还且属主可弹+退避证据；T23 BATCH→PENDING；T24 直发双向；T25 计数上限 STOP 直发 |

T-01 完成标准对照：三态完整覆盖 ✓、错误 ACK ✓、无 ACK ✓、并发 ACK ✓、直发回退 ✓。

## 6. T-02 制件冻结

- 版本 **4.3.1.354**；制件 `build/ne302_App_signed_v4.3.1.354_pkg.bin`（3,890,400 B），
  SHA256 `169a5a2ad556249650b2633dfb47f7cb8d93a33078cfcac159ede3c2230476e7`。
- 源码↔制件对应：源码归档 = 本报告 HEAD 的 git archive；构建工具链 ArmGNU 15.2.rel1 + stedgeai
  4.0.1（复现配方同 DELIVERY.md——clone+同名分支）。
- 交付包 `build/delivery_final/` 已刷新：350（设备运行基线）+ 354（代码终版候选，**未部署**）+
  352/353（历史候选，供增量对照）+ 模型包 + 源码归档 + DELIVERY.md + SHA256SUMS（自校验 OK）。
- 英文 PR 稿 `docsnap/PR_DRAFT.md` 已同步 354。

## 7. 边界遵守确认

- 未动：检测模型、预处理、阈值（0.30）、抓拍分辨率（720p）、4MP、内存越界根因、MQTT 内存护栏、
  检测稳定性、推理性能、分块上传确认机制、其他重构。
- 非 Docsnap 调用方返回值契约不变（`capture_request` 返回值语义未改，响应结构仅新增字段）。
- 设备保持 350 运行；354 烧录、最小真机验收、上游 PR、Release 等待单独授权。
