---
{
  "name": "bw_observer",
  "description": "通过本机触控按钮开始或停止事件观察，分段记录环境音频和定时图片，并生成事件记忆。启动时可选择原始媒体保留时长。",
  "author": "bw_genius",
  "metadata": {
    "category": ["utility"],
    "tags": ["event-memory", "observer", "audio", "camera", "retention"],
    "peripherals": ["display"],
    "cap_groups": ["cap_lua"],
    "manage_mode": "readonly"
  },
  "execution": {
    "entry": "scripts/observe.lua",
    "args": {"retention_hours": 24},
    "order": 5,
    "visible": true
  }
}
---
# 事件观察

从设备屏幕启动本技能。长按“开始观察”后，博维小天才会以 10 秒音频分段和 15 秒图片快照记录环境；点击“停止并生成记忆”后完成上传、分析和事件记忆写入。

原始音频和图片默认保留 24 小时。启动参数 `retention_hours` 可设为 0–720 的整数；0 表示分析并成功写入记忆后尽快删除原始媒体。
