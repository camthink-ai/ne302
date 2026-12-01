# 一次性提交报告：App 4.3.1.353（两项核心修复闭合 + 测试经真实协调器逻辑）

日期：2026-11-30。分支：`feat/ne302-docsnap-neomind`（fork `harryhua-ai/ne301`，HEAD=`fe59ebad`）。
以 `459e8c8b` 为基线的本轮增量共 3 提交：`ce7cfc3f`（生产代码）/ `ff6eba7c`（测试+桩）/ `fe59ebad`（本报告+PR 稿刷新）。
设备保持 350 运行；353 未烧录；上游 PR / Release 继续 HOLD。

## 1. Problem 1 修复：上传结果三态穿透真实协调器链

**审查点**：`enqueue_capture` INSTANT 分支无条件返回 `AICAM_OK`（upload 失败 docsnap 仍闪灯）；image_id 先于持久化生成（非空 id ≠ 照片已安全保存）。

**修复**（`upload_coordinator.c` / `.h` / `system_service.c` / `docsnap_service.c`）：
- 新增三态结果契约 `UCC_OUTCOME_LOST(-1) / PENDING(0) / CONFIRMED(1)`，`enqueue_capture` 尾参 `int *outcome`，入口默认 LOST。
- INSTANT 分支传播 `upload_one_record` 真实返回值：OK→CONFIRMED，失败→PENDING（记录已持久化，绝不报 LOST）。
- storage-full 直发回退（`direct_publish_capture`）：OK→CONFIRMED，失败→LOST。
- LOCAL_ONLY / BATCH / SCHEDULED / default→PENDING。
- `system_service_capture_request` 在协调器路径传 `&coord_outcome`；**LOST 时清空 resp.image_id** ——配合 352 已引入的入口清空，保证"非空 id = 本轮照片确实幸存（已持久化或已确认）"。
- docsnap 三态执行（与审查的三态表逐行对应）：
  - 抓拍或保存失败（id 空）→ 不闩、不闪、下轮重试；
  - 已持久上传失败（id 非空 + 非 OK）→ 闩、不闪、记录 PENDING 由协调器补传；
  - 本照片确认成功（id 非空 + OK）→ 闩、闪灯一次。

## 2. Problem 2 修复：PUBACK 与当前照片消息 ID 匹配，不匹配项不丢弃

**审查点**：`upload_one_record` 仍等任意 PUBACK；共享 ACK 队列的不匹配确认可能属于另一并发上传任务，不能直接丢弃。

**修复**（`puback_match.{c,h}` / `mqtt_service.{c,h}` / `upload_coordinator.c`）：
- 新增 `puback_match_keep(mid, budget, now, pop, requeue, ctx)`：弹出 ack 直到命中本消息 id 或预算耗尽；**不匹配 id 经 `requeue_ack` 归还队列**（其属主仍可弹出），永不充当本照片的确认。`puback_match_wait` = requeue 为 NULL 的 legacy 包装（保留 352 语义）。
- 新固件 API `mqtt_service_requeue_acked_msg_id(int mid)`：`osMessageQueuePut` 回 ack 队列。
- 接线：`upload_one_record` 单图确认段（`uc_pop_acked_msg_id` / `uc_requeue_acked_msg_id` 桥接）与 `direct_publish_capture` 单图路径均改用 `puback_match_keep`；分块路径返回块数非消息 id，保留既有事件等待并在代码注明原因。

## 3. 回归测试：经实际协调器逻辑（非模拟返回值）

新增 `docsnap/test_coord_outcome_host.c` + `docsnap/host_stubs_coord/`（19 个桩头）：**直接编译真实 `upload_coordinator.c`**（连同真实 `puback_match.c`、真实 cJSON），仅外围（文件系统 / MQTT broker / 存储 / 唤醒调度）为脚本化 fake。宿主验证命令在文件头注释。

| 用例 | 场景 | 断言（全部通过实际协调器代码） |
|---|---|---|
| T18 | 发布成功 + 本消息 id PUBACK | 返回 OK / outcome=CONFIRMED；记录 meta state=SENT |
| T19 | PUBACK 永不到达 | 返回非 OK / outcome=PENDING；记录保留 pending 态供补传 |
| T20 | 持久化失败 + 直发失败 | outcome=LOST（无照片幸存） |
| T21 | 满盘但直发投递成功 | 返回 OK / outcome=CONFIRMED |
| T22 | 队首为他消息陈旧 PUBACK(7)，本消息 120 在后 | 7 **被重入队不丢弃**（requeue 计数=1，之后仍可由属主弹出）、120 才是本照片的确认 |
| T23 | BATCH 模式 | 返回 OK / outcome=PENDING；记录已持久化 |

`docsnap/test_puback_match_host.c` 扩至 T17a-h：新增 keep 变体（T17f 不匹配归还后本 id 确认；T17g 多个不匹配全部保留；T17h 归还钩子存在时超时仍=0）。`docsnap/test_docsnap_host.c` T1-T16 维持 ALL PASS（本轮未改动其覆盖的生产逻辑）。

**运行结果**：三套全部 `RESULT: ALL PASS`（T1-T16 / T17a-h / T18-T23）。

## 4. 版本与制件

- 版本：**4.3.1.353**（352 已构建过，按"同一版本号不对应两种固件"纪律顺延；351/352 取消候选资格）。
- 制件：`build/ne302_App_signed_v4.3.1.353_pkg.bin`，3,889,760 B，
  SHA256 `ce88197c894d41bddd1a20f79ac8bd73f4ca0d4a1c1ce5b50732b83bb21a001f`。
- 交付包 `build/delivery_final/`（本仓库内）：350（设备运行基线）+ 352（历史候选，供 352→353 增量对照）+ 353（代码终版候选）+ 模型包 + 源码归档 `ne302-docsnap-src-fe59ebad.tar.gz`（SHA `114d9096…`）+ DELIVERY.md + SHA256SUMS（5 项自校验 OK）。
- PR 冻结稿 `docsnap/PR_DRAFT.md` 已刷新至 353。

## 5. 边界确认

- 未扩大范围：无模型、预处理、4MP、性能改动；350 生产行为除两项修复外不变。
- 不重复已通过测试：T1-T14 浸泡期验证与 350 真机证据原样引用，未重跑真机。
- 350 继续运行；353 烧录、上游 PR、Release 等待单独授权。
