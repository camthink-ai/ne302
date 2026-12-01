# Docsnap 本地 MQTT 端到端验证（Harry 指示：NeoMind 应用侧不作为验证目标，
# 以"本地 MQTT 能收到图片上行"为准；photo_ack 可由测试侧注入）

前置：brew mosquitto 已装（mosquitto/mosquitto_sub/mosquitto_pub ✓）。
设备：NE302（IP 由 DHCP 分配，以串口 `wl2 ip:` 为准；Web 凭据经环境变量
`DOCSNAP_AUTH` 提供，格式 `user:pass`，勿入库）。
固件：App 4.3.1.350 = 7e3344c4…（SWD 双槽部署）。

## 语义（rev G：发即闪）

- **闪灯 = 发布成功即闪**（capture_request 为 fast-fail，OK 即已走发布路径）。
- **photo_ack 不再驱动闪灯**——注入 ack 只验证"邮箱回收+幂等去重"链路
  （串口 `photo_ack confirmed`，无闪灯）。生产 NeoMind 未配置 ack 规则，
  属正常（非功能缺口）。

## 步骤

1. 本机起 broker：   ./run_broker.sh          （mosquitto -p 1883，日志 broker.log）
2. 配设备 MQTT 指向本机（qos=1 建议；350 起图片发布路径已硬钳制 ≥1）：
   curl -u "$DOCSNAP_AUTH" http://<设备IP>/api/v1/apps/mqtt/config     # 先看现值
   curl -u "$DOCSNAP_AUTH" -X POST .../apps/mqtt/config -d '{"broker":{"host":"<Mac IP>","port":1883},"qos":{"data_report_qos":1,"data_receive_qos":1}}'
   curl -u "$DOCSNAP_AUTH" -X POST .../apps/mqtt/connect
   （注意：改完 qos 后刷新页面核对 GET——web 页全量表单保存会把 qos 写回旧值）
3. 开上行监听：      ./watch_uplink.sh        （订阅 ne302/#，落盘 uplink.log）
4. 放纸触发（AI 管线运行中，DocPresence 检出即自动拍照上传）
5. 预期：串口 `captured id=... -> PLACED` + `soft blink sent`；**补光灯柔闪一次**；
   uplink.log 出现同 image_id 的完整报文
6. 行为矩阵本地演练（ack 语义=回收+去重，均无闪灯）：
   重复同 id ack → `duplicate`；无 id ack → 拒；未知 id → 拒；
   拍照后断 broker → 恢复 broker → 协调器自动重传上行（补传不经过 docsnap，无闪灯）

本机实测参数：设备 MAC 04:ec:a9:20:00:6c → 主题 id `20006C`
→ 上行 `ne302/20006C/upload/report`，下行 `ne302/20006C/down/control`
