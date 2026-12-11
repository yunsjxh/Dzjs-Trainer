# 电子教室兼容性矩阵（采集模板）

本表用于记录**真机验证结果**。没有跑过的行请留空，不要凭规则表反推——
"规则里写了"和"这台机器上确实有效"是两件事。

采集工具：`tools/Collect-EduProduct.ps1`（只读，不修改系统）。

## 一、已从公开源码/文档确认的部分

| 产品 | 学生端进程 | 服务 | 广播窗口特征 | 数据来源 |
| --- | --- | --- | --- | --- |
| 极域 | `StudentMain.exe` | `TDFileFilter`（U 盘过滤） | 标题含"广播/共享/演示" | 项目原有实现 |
| 伽卡他卡 | `Smonitor.exe`、`Student.exe` | `Smsvc` | 待采集 | 公开教程（多来源一致） |
| 红蜘蛛 | `REDAgent.exe` | 待采集 | 待采集 | 公开资料（安装目录 `3000soft`） |
| 联想传奇 | `PsGhost.exe`、`Student.exe` | 待采集 | 待采集 | 公开脱控教程（会被重新拉起） |
| Veyon | `veyon-server.exe`、`veyon-worker.exe` | 待采集 | 窗口标题 `Veyon Demo` | 官方源码 `plugins/demo/DemoClient.cpp` |
| 机房管理助手 | `jfglzs` / `jfglzsp` / `jfglzsn` / `prozs` / `przs` / `zmserv`，7.5+ 随机名 | `zmserv` | 待采集 | MythwareToolkit `src/assistant.cpp` |

## 二、待采集（每台机器填一行）

| 机器/系统 | 产品与版本 | 学生端进程（名称+路径） | 服务（名称+路径） | 广播时窗口标题/类名 | 结束进程后是否被拉起 | 注入是否成功 | 窗口化是否生效 | 键鼠解锁是否生效 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 例：Win10 22H2 x64 | 伽卡他卡 x.y | `Smonitor.exe` @ `C:\Program Files\gakataka\Student` | `Smsvc` | 待填 | 是/否 | 是/否 | 是/否 | 是/否 |

## 三、采集步骤

```powershell
# 目标机器上，教师端正在广播时运行
powershell -ExecutionPolicy Bypass -File tools\Collect-EduProduct.ps1 -Output edu-report.txt
```

报告包含：可疑学生端进程（含签名者）、非微软服务、顶层窗口（类名/标题/进程）、
已安装程序条目。把报告里与本产品相关的行填进上表。

## 四、判定规则

- **识别有效**：`--edu-list` 能列出该产品，且路径与安装目录一致
- **注入有效**：日志出现 `[产品] 已自动注入 <exe> [PID]`，且退出程序后目标进程正常
- **窗口化有效**：广播开始后窗口变为可移动/可缩放，且不遮挡教师端画面
- **解锁有效**：教师端锁定键鼠后，本地键鼠可用
- **结束有效**：`--edu-end <产品>` 后 30 秒内没有重新出现

任何一项未通过，就在对应列写"否"并附日志片段，不要留空或写"应该可以"。
