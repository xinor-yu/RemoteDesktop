# 远程桌面系统 RemoteDesktop

[![CI](https://github.com/xinor-yu/RemoteDesktop/actions/workflows/ci.yml/badge.svg)](https://github.com/xinor-yu/RemoteDesktop/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
![Platform: Windows](https://img.shields.io/badge/%E5%AE%A2%E6%88%B7%E7%AB%AF-Windows%2010%2F11-blue)
![Go](https://img.shields.io/badge/%E4%B8%AD%E7%BB%A7-Go%201.21%2B-00ADD8)

> English version: [README.en.md](README.en.md)　|　详细设计文档：[docs/](docs/)（英文）
>
> 课程期末项目 · 原生 Win32 三端 + Go 中继 · 复用 Windows 自带 RDP 能力
>
> 两台 Windows 电脑各运行一个 `RemoteDesktop.exe`，通过自建中继按「设备 ID」会合，
> 即可跨网看到对方桌面；对方在弹窗中授权后，才能操作键鼠。

---

## 1. 项目概述

本项目实现一套**跨网远程桌面 / 远程协助**系统：主控端观看并操作被控端桌面，
被控端全程可见会话状态并可随时撤销控制权。

设计上刻意**不自研媒体层**：

| 目标 | 实现手段 |
|---|---|
| 看到桌面、远程键鼠 | 复用系统 COM 组件 `IRDPSRAPISharingSession`（被控）与 `IRDPSRAPIViewer`（主控） |
| 跨网会合（双方都没有公网 IP） | 自建 Go 中继，按设备 ID 配对，配对后**透明转发 TCP 字节** |
| 原生界面、免安装、差环境可用 | 纯 Win32 + 通用控件 + `.rc`，`/MT` 静态 CRT，无安装器、不写注册表、不装服务 |
| 少依赖 | C++ 只用系统 DLL；中继只用 Go 标准库（零第三方包） |

因此本项目的工程量集中在**中继协议、NAT 穿透的会合逻辑、RDP 邀请（invitation）的结构化改写、
OLE 控件宿主、会话/控制权状态机、以及差环境下的诊断与降级**。

规模：C++ 88 个文件约 2.1 万行（含单元测试），Go 31 个文件约 6 千行（含测试）。

---

## 2. 功能特性

### 2.1 已实现并实测

| 能力 | 说明 |
|---|---|
| **单窗口双角色客户端** | 一个 `RemoteDesktop.exe` 同时具备「被控端」与「主控端」能力，日常只需这一个文件 |
| **设备 ID 会合** | 首次运行自动生成 `<主机名>-<随机串>` 并写入配置；对方填 ID 即可连接，不需要知道 IP |
| **被控端授权** | 被连接时弹出「是否允许」窗口，30 秒内不作答视为拒绝（超时返回明确错误码） |
| **观看与控制分离** | 连接成功后默认**只能看**；主控端需点「请求控制」，被控端批准后键鼠才生效 |
| **控制权互斥与撤销** | 同一被控端同时只有 1 个控制者；新控制者获批前先撤销旧的；被控端可一键收回 |
| **1 被控 : N 主控** | 每个主控一条独立 RDP 隧道、独立 attendee，互不影响；一个断开不影响其他 |
| **公网中继（TLS + 令牌）** | 中继支持 TLS 1.2/1.3、预共享令牌鉴权、客户端证书指纹固定（pin），可在公网服务器部署 |
| **内嵌中继（零配置）** | 客户端自带一个 `relayd` 资源，启动时释放并校验 SHA-256 后在本机随机端口启动，局域网内可直接互联 |
| **局域网设备发现** | UDP 47830 广播发现同网段设备（仅作提示，配对仍走协议与用户授权） |
| **状态栏与结构化日志** | 底部单行状态栏汇总「状态 / 在线设备 / 中继模式 / 快捷键」；日志为 `k=v` 键值格式，敏感字段脱敏 |
| **一键诊断** | 中继不可达时自动在后台探测 TLS 段、令牌、注册三条链路，把结论写进日志与状态栏 |
| **关闭看门狗** | 退出时若活动 RDP 会话阻塞，5 秒内强制结束，不留僵死窗口 |
| **侧信道能力** | 基于 RDP 虚拟通道的白名单命令执行、HTTPS 下载、文件传输（`extensions/`，被控端与独立客户端 `RdpClient.exe` 已接入，统一客户端暂未提供命令面板） |

### 2.2 明确不做

- 不自研 RDP 协议、不自研屏幕采集与编码、不做 P2P 打洞；
- 不提供 Linux / macOS 客户端（中继是跨平台的，客户端依赖 Windows RDP COM）；
- 不实现隐藏进程、注入、绕过 UAC 或安全软件、静默常驻。

---

## 3. 系统架构

```text
        主控端 RemoteDesktop.exe                        被控端 RemoteDesktop.exe
 ┌──────────────────────────────────┐        ┌──────────────────────────────────┐
 │ UnifiedWindow (Win32 UI, STA)    │        │ UnifiedWindow (Win32 UI, STA)    │
 │   ├─ 设备 ID / 连接面板           │        │   ├─ 本机设备 ID / 授权弹窗       │
 │   ├─ ViewerHost ── OLE 内嵌       │        │   ├─ ServerApp ── RDPSession      │
 │   │     IRDPSRAPIViewer 控件      │        │   │     SharingSession (COM)     │
 │   └─ 状态栏 / 日志                │        │   └─ 状态栏 / 日志                │
 │ ClientSession ── CONN/WAIT/MATCH ─┼──┐  ┌──┼── RelayControl ── REG (Control)   │
 │ LocalProxy (本机回环 → 隧道)      │  │  │  │ SlotWorker × N ── SLOT (Data)     │
 └──────────────────────────────────┘  │  │  └──────────────────────────────────┘
                                        ▼  ▼
                              ┌───────────────────────────┐
                              │  relayd (Go, TCP 7443)    │
                              │  会话表 keyHash → session │
                              │  配对表 joinID → 隧道     │
                              │  配对后纯字节转发，不解析 │
                              └───────────────────────────┘
```

### 3.1 一次连接的完整时序

1. 被控端启动本机 RDP 分享会话（`RDPSession.Open()`），生成 invitation，并向中继 `REG` 注册；
2. 主控端向中继 `CONN`，中继回 `WAIT` 并把 `JOIN` 转给被控端；
3. 被控端向用户弹出授权窗口；用户点「允许」后，被控端新开一条 TCP 到中继发 `SLOT`；
4. 中继把两条连接配对（`MATCH`），此后**双方之间只是字节流**；
5. 被控端在这条流上先写 `INVITE` 前导帧（invitation 原文），再连接本机 RDP 监听端口并双向转发；
6. 主控端读前导帧，把 invitation 里的端点地址改写成自己的本机回环地址，交给内嵌 Viewer 控件连接；
7. Viewer 与本机代理、代理与中继隧道、隧道与被控端 RDP 监听，逐段互泵，画面与键鼠全部在这条链路内。

中继只看到密文索引（`sha256(设备ID)` 前 8 字节）和 invitation 的字节长度，既不理解 RDP，也不理解 XML。

### 3.2 模块职责

| 目录 | 职责 |
|---|---|
| `common/` | 公共 C++ 库：协议编解码、Winsock 封装、Schannel TLS、日志、XML、invitation 解析与改写、路径约束、SHA-256、UTF 转换、侧信道编解码 |
| `app/` | 统一客户端 `RemoteDesktop.exe`：单窗口双角色、内嵌中继管理、局域网发现、状态栏 |
| `client/` | 独立主控端 `RdpClient.exe`：OLE Viewer 宿主、本机代理、邀请读取与改写、侧信道 |
| `server/` | 独立被控端 `RdpServer.exe`：RDP 分享会话、中继控制通道、Slot 工作线程、attendee 策略、侧信道服务端 |
| `relay/` | Go 中继 `relayd`：PROTO-1 握手、会话/配对表、TLS、令牌鉴权、字节泵 |
| `extensions/` | 白名单命令执行、HTTPS 下载、文件传输（含单元测试） |
| `tests/` | 集成 / 验收 / 安全 / 弱网测试脚本与弱网代理工具 |
| `tools/suite/` | 单文件打包器（`RdpSuite.exe`，把三端打进一个 exe 做演示） |
| `prototypes/` | 早期验证 RDP COM 能力的独立原型（保留作参考） |
| `scripts/` | 构建与打包脚本 |

---

## 4. 中继协议 PROTO-1 v1.0.4

> 本协议是本项目唯一的跨模块契约。线格式自 v1.0.0 冻结，v1.0.4 只调整默认超时值。

### 4.1 传输与编码

- TCP，默认端口 `7443`；
- 握手阶段为 ASCII 文本行，**每行以 CRLF 结尾**，单行最大 **512 字节**（含 CRLF），超长即 `ERR 1002` 并断开；
- 字段以单个空格分隔，关键字大写，数值十进制；仅允许 `0x20`–`0x7E`；
- 配对成功后除 `INVITE` 前导帧外，中继不再解释任何字节。

### 4.2 标识符

| 名称 | 语法 | 说明 |
|---|---|---|
| `key`（设备 ID） | `[A-Za-z0-9_-]{8,64}` | 中继只保存 `sha256(key)` 前 8 字节用于建表与日志 |
| `sessionID` | 16 位小写十六进制 | 每次 `REG` 分配 |
| `slotToken` | 32 位小写十六进制 | 会话级令牌，被控端开数据槽时出示 |
| `joinID` | 16 位小写十六进制 | 每个主控连接一个配对 ID |
| `serverName` / `clientName` | `[A-Za-z0-9_.-]{1,32}` | 仅用于日志与展示；非 ASCII 名称由客户端自动转写后再上线 |

### 4.3 握手

```text
Server → Relay : REG  1 <key> <serverName>
Relay  → Server: OK   1 <sessionID> <slotToken> <ttlSec>

Client → Relay : CONN 1 <key> <clientName>
Relay  → Client: WAIT 1 <joinID> <waitTimeoutSec>
Relay  → Server: JOIN 1 <joinID> <clientName>
Server → Relay : SLOT 1 <slotToken> <joinID>      （新 TCP 连接）
Relay  → Server: OK   1                            （此连接转为原始字节）
Relay  → Client: MATCH 1 <joinID>                  （此连接转为原始字节）
```

要点：

- 同一设备 ID 再次 `REG` 视为接管：旧控制连接收到 `ERR 1013` 后断开，支持被控端重启/提权重连；
- 没有在线被控端时立即回 `ERR 1005`，不排队占用资源，客户端按 1/2/4/5 秒退避重试；
- `WAIT` 到 `SLOT` 的等待窗口默认 **30 秒**，这同时就是被控端用户的授权作答时间；
- `(slotToken, joinID)` 组合只能成功一次。

### 4.4 INVITE 前导帧

配对成功后，被控端**第一个动作**是在数据通道上写：

```text
INVITE 1 <len>\r\n<len 字节 invitation UTF-8 原文>
```

主控端校验后精确读取 `len` 字节，再进入 RDP 字节流。中继对这一帧完全透明。

### 4.5 控制通道消息

`JOIN` / `PING` / `PONG` / `ERR` / `BYE`，所有消息第二个字段都是版本号 `1`。
收到 `PING` 必须回 `PONG`；未知消息忽略并记 debug 日志（为扩展保留）。

### 4.6 错误码

| 码 | 名称 | 触发场景 | 对端应对 |
|---|---|---|---|
| 1001 | `BAD_VERSION` | 版本号 ≠ 1 | 断开，提示升级 |
| 1002 | `BAD_MESSAGE` | 语法/字段/字符集/行超长 | 断开，记录日志 |
| 1003 | `INVALID_KEY` | 设备 ID 长度或字符集非法 | 断开，提示用户 |
| 1004 | `BAD_SLOT` | slotToken 不匹配或已失效 | 被控端重新注册 |
| 1005 | `NO_SERVER` | 该 ID 没有在线被控端 | 退避重试 |
| 1006 | `STALE_JOIN` | joinID 未知或已过期 | 忽略 |
| 1007 | `UNAUTHORIZED` | 未通过令牌鉴权 | 检查令牌 |
| 1008 | `TIMEOUT` | 握手/等槽超时 | 断开重连 |
| 1010 | `LIMIT` | 超过 pending/clients/slots 上限 | 降频重试 |
| 1011 | `SHUTTING_DOWN` | 中继正在停止 | 稍后重连 |
| 1012 | `BAD_ROLE` | 该连接角色不允许此消息 | 断开 |
| 1013 | `SUPERSEDED` | 同 ID 新控制连接接管 | 旧被控端退出或重连 |

错误行格式 `ERR 1 <code> <text>`，`text` 为短标识，不含敏感信息。

### 4.7 超时与上限（默认值，均可在中继配置中调整）

| 项 | 默认 | 含义 |
|---|---|---|
| `handshakeTimeout` | 10s | 首行与握手段读取超时 |
| `clientMatchTimeout` | 30s | 主控 `WAIT` → `MATCH` |
| `slotAttachTimeout` | 30s | 等待 `SLOT`，即被控端授权窗口 |
| `controlIdleTimeout` | 90s | 控制通道无消息判定离线 |
| `controlPingInterval` | 30s | 被控端心跳间隔 |
| `maxLineBytes` | 512 | 握手行上限 |
| `maxPendingClients` | 32 | 全局未配对主控上限 |
| `maxClientsPerSession` | 8 | 单被控端并发主控上限 |
| `maxSlotsPerSession` | 8 | 单会话未完成握手的 SLOT 上限 |
| `drainTimeout` | 2s | 单向 EOF 后等待另一方向的时长 |

### 4.8 断开语义

- 任一端关闭数据通道：中继立即向对端半关闭，`drainTimeout` 后彻底释放该配对；
- 控制通道断开：会话标记关闭，已有隧道不立即断开（允许继续观看），但不再接受新连接；
- 中继停止：向所有控制通道发 `BYE` 并关闭全部连接；
- 所有清理幂等，令牌随会话结束失效。

---

## 5. 会话与控制权

### 5.1 一对一

一个被控端 = 一个 RDP 分享会话 + 一条控制连接；每个主控端 = 一条独立的数据槽 + 一条独立 RDP 连接。

**不允许**把同一条 RDP 字节流复制给多个主控：RDP 是有状态、带加密与流控的双向会话，复制字节流必然破坏状态机。
多主控通过「每个主控一条独立隧道 + 分享会话接受多个 attendee」实现。

### 5.2 控制权规则

| 规则 | 行为 |
|---|---|
| 连接到即观看 | attendee 连入时被设为只读级别（不设级别则分享会话不发送画面） |
| 申请控制 | 主控端点「请求控制」→ 被控端弹窗 → 批准后提升为可交互 |
| 全局互斥 | 同一被控端同时只有一个可交互 attendee；新者获批前先撤销旧者 |
| 撤销 | 被控端可随时把控制者降回只读，界面显示当前控制者 |
| 断开即释放 | 控制者断开、会话关闭、进程退出都清空控制者状态 |

### 5.3 失败与清理

| 场景 | 用户可见结果 | 清理动作 |
|---|---|---|
| 中继不可达 | 状态栏显示「无法连接中继」+ 诊断结论 | 关闭 socket、不残留线程 |
| 设备 ID 非法 | 连接前即提示格式错误 | 不发起连接 |
| 被控端不在线 | 提示「对方设备不在线」，自动退避重试 | 关闭 socket |
| 30 秒未授权 | 提示「对方未在规定时间内授权」 | 关闭隧道 |
| 邀请格式异常 | 提示「invitation 格式不支持」 | 关闭隧道、释放 OLE 对象 |
| 隧道中断 | 提示断开原因，不自动重连（避免意外接管） | 先停代理、再关隧道、最后释放控件 |

---

## 6. 配置

### 6.1 客户端 `remotedesktop.ini`

查找顺序：**exe 同目录（便携模式）** → `%LOCALAPPDATA%\RdpUnified\remotedesktop.ini`。
便携模式优先，便于把整个目录拷到 U 盘或测试机。

```ini
[device]
id=MYPC-3F7A19            ; 本机设备 ID，8..64 位字母/数字/下划线/短横线；留空自动生成
name=我的电脑              ; 显示名（可中文，上线时自动转写为协议安全字符）

[relay]
host=relay.example.com    ; 中继地址；留空则只用本机内嵌中继
port=7443                 ; 默认 7443
tls=1                     ; 1=启用 TLS
token=<预共享令牌>         ; 与服务端 authToken 一致；服务端未开启则留空
tls_pin=<64 位十六进制>     ; 中继证书叶子 DER 的 SHA-256，用于指纹固定

[session]
require_approval=1        ; 被连接时必须弹窗授权（默认 1，建议不要关）
smart_sizing=1            ; 画面随窗口自适应

[log]
level=info                ; debug | info | warn | error
file=logs\remotedesktop.log
```

### 6.2 命令行（优先级高于 INI）

```text
--relay <host:port>    --relay-tls        --relay-token <token>   --relay-tls-pin <hex>
--device-id <id>       --name <name>      --connect <设备ID>      --log-level <level>
--no-sharing           --no-approval
```

- `--connect <设备ID>`：启动后自动发起连接；
- `--no-sharing`：不启动本机分享会话（同机双实例自测时给「观看方」用，否则同一 OS 会话只能有一个分享会话）；
- `--no-approval`：关闭授权弹窗自动允许（仅用于自动化测试）。

### 6.3 环境变量

`RDP_RELAY_HOST`、`RDP_RELAY_PORT`、`RDP_RELAY_TLS`、`RDP_RELAY_TOKEN`、`RDP_RELAY_TLS_PIN`、
`RDP_DEVICE_ID`、`RDP_DISPLAY_NAME`。

### 6.4 中继 `relay.json`

优先级（低 → 高）：内置默认值 → JSON 文件 → 环境变量 → 命令行参数。

```json
{
  "listen": ":7443",
  "handshakeTimeout": "10s",
  "clientMatchTimeout": "30s",
  "slotAttachTimeout": "30s",
  "controlIdleTimeout": "90s",
  "controlPingInterval": "30s",
  "drainTimeout": "2s",
  "maxLineBytes": 512,
  "maxPendingClients": 32,
  "maxClientsPerSession": 8,
  "maxSlotsPerSession": 8,
  "logLevel": "info",
  "logFile": "",

  "tlsCert": "/etc/rdp-relay/tls/relay-cert.pem",
  "tlsKey":  "/etc/rdp-relay/tls/relay-key.pem",
  "authToken": "<预共享令牌>"
}
```

注意：

- 配置解析启用 `DisallowUnknownFields`，**未知字段会导致启动失败**；
- `tlsCert` 与 `tlsKey` 必须同时提供或同时留空；
- 只开 TLS 不开令牌、或只开令牌不开 TLS 都可以，但公网部署建议两者都开；
- 命令行：`-config` / `-listen` / `-log-level` / `-log-file` / `-auth-token` / `-tls-cert` / `-tls-key` / `-tls-auto` / `-version`。

### 6.5 日志

| 端 | 默认位置 |
|---|---|
| 客户端 | `%LOCALAPPDATA%\RdpUnified\logs\remotedesktop.log`（便携模式在 exe 目录 `logs\`） |
| 内嵌中继 | 同目录 `logs\relay-auto-<端口>.log` |
| 独立中继 | 由 `-log-file` / `logFile` 指定，未指定则输出到标准错误 |

格式为 `ts=... level=... event=... k=v ...`。**不记录**设备 ID 明文之外的密钥材料、invitation 原文、文件内容。

---

## 7. 使用说明

### 7.1 两台电脑都装了程序后

1. 双击 `RemoteDesktop.exe`（或带 `--relay <中继地址>:7443` 启动）；
2. 窗口顶部显示本机设备 ID 与显示名，底部状态栏显示当前状态；
3. 在 A 机的「目标设备 ID」填入 B 机的 ID，点「连接」；
4. B 机弹出授权窗口，点「允许」；
5. A 机窗口出现 B 机桌面（此时只读）；
6. 需要操作时点「请求控制」，B 机批准后键鼠生效；
7. B 机可随时「收回控制」或「断开」。

### 7.2 局域网零配置

不填 `[relay] host` 时，客户端会释放内嵌中继并在本机随机端口启动，
同时通过 UDP 47830 发现同网段的其他实例。双方在同一网段时可直接按设备 ID 互连，
无需任何服务器（内嵌中继为明文、无令牌，**仅限可信局域网**）。

### 7.3 状态栏含义

```text
<会话状态> | 在线设备 N | Relay <模式> | 按 ESC 退出全屏
```

`Relay` 模式显示 `内置`（内嵌中继）、`外部`（配置了中继地址）或 `离线`；
连接失败时状态栏会给出中继诊断结论（TLS / 令牌 / 注册哪一段失败）。

---

## 8. 公网中继部署（Linux）

以 Ubuntu 22.04 / x86_64 为例，已在公网 Linux 服务器上按此流程实际部署验证。

**1) 安装目录与账号**

```bash
sudo install -d -m 0755 /opt/rdp-relay /etc/rdp-relay
sudo useradd --system --no-create-home --shell /usr/sbin/nologin rdprelay
sudo install -m 0755 relayd /opt/rdp-relay/relayd
sudo chown rdprelay:rdprelay /opt/rdp-relay/relayd
```

**2) 自签证书（必须带服务器 IP 的 SAN）**

```bash
sudo install -d -m 0755 /etc/rdp-relay/tls
sudo openssl req -x509 -newkey rsa:2048 -nodes -days 825 \
  -keyout /etc/rdp-relay/tls/relay-key.pem \
  -out    /etc/rdp-relay/tls/relay-cert.pem \
  -subj "/CN=rdp-relay" \
  -addext "subjectAltName=IP:<公网IP>,DNS:localhost" \
  -addext "extendedKeyUsage=serverAuth"
sudo chown root:rdprelay /etc/rdp-relay/tls/*.pem
sudo chmod 640 /etc/rdp-relay/tls/relay-key.pem
sudo chmod 644 /etc/rdp-relay/tls/relay-cert.pem

# 客户端要填的指纹（小写 64 位十六进制）
openssl x509 -in /etc/rdp-relay/tls/relay-cert.pem -outform DER | sha256sum | cut -c1-64
```

**3) 预共享令牌**

```bash
umask 077
openssl rand -hex 32 > /root/relay-auth-token.txt
```

**4) 配置** `/etc/rdp-relay/relay.json`：把第 2、3 步的证书路径与令牌写进 §6.4 的 JSON。

**5) systemd 常驻**

```ini
[Unit]
Description=RDP Relay Server
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=rdprelay
Group=rdprelay
ExecStart=/opt/rdp-relay/relayd -config /etc/rdp-relay/relay.json
Restart=on-failure
RestartSec=2
TimeoutStopSec=15
LimitNOFILE=65536
NoNewPrivileges=true
PrivateTmp=true
ProtectSystem=full
ProtectHome=true

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload && sudo systemctl enable --now relayd
journalctl -u relayd -n 3 --no-pager
```

启动日志应包含 `"event":"startup"`、`"tls":true`、`"tls_fp_sha256":"<与第 2 步一致>"`、`"auth_required":true`。

**6) 放行端口**：安全组入方向 **TCP 7443**；不需要 UDP。前置代理必须是 TCP 四层转发（七层代理会破坏行协议）。

**7) 验证**

```bash
# 未带令牌必须被拒（期望 ERR 1 1007 UNAUTHORIZED）
printf 'REG 1 aaaaaaaa probe\r\n' | timeout 5 \
  openssl s_client -quiet -connect 127.0.0.1:7443 -servername localhost 2>/dev/null

# 带正确令牌应返回 AUTHOK 1
printf "AUTH 1 $(cat /root/relay-auth-token.txt)\r\nREG 1\r\n" | timeout 5 \
  openssl s_client -quiet -connect 127.0.0.1:7443 -servername localhost 2>/dev/null
```

**8) 回滚**：替换二进制前先 `cp -a relayd relayd.bak.$(date +%Y%m%d%H%M)`；
回退到不认识 `tlsCert` 的旧版时**必须同时回退配置**，否则 `DisallowUnknownFields` 会让它启动失败。

---

## 9. 构建

### 9.1 环境要求

| 组件 | 版本 |
|---|---|
| Windows | 10 / 11（目标机 Win7 SP1+） |
| Visual Studio | 2022 BuildTools（MSVC v143）+ C++ 工作负载 |
| Windows SDK | 10.0.26100 |
| Go | 1.21+（本机 1.27.4） |
| PowerShell | 5.1 |

编译约束：`/MT` 静态 CRT、`/std:c++17`、`_WIN32_WINNT=0x0601`、Unicode。

### 9.2 命令

> 顺序很重要：先构建 Go 中继，再构建 C++。统一客户端会把中继二进制作为资源嵌入自身，
> 顺序反了会得到不含内嵌中继的 `RemoteDesktop.exe`（约 1 MB 而不是 11 MB）。

```powershell
# 1) Go 中继 + 弱网代理工具
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target build

# 1b) 发行包用的三平台中继（linux-amd64 / linux-arm64 / windows-amd64，静态、已 strip）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target dist

# 2) C++ 全部（x86 + x64，Release）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build.ps1 -Target all -Arch both -Configuration Release

# 只构建某个模块：common | tests | exttests | client | server | app | protos | suite | clean
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build.ps1 -Target app -Arch x64
```

### 9.3 产物

```text
build\x64\Release\RemoteDesktop.exe     统一客户端（内嵌中继，约 11 MB 未压缩）
build\x64\Release\RdpClient.exe         独立主控端
build\x64\Release\RdpServer.exe         独立被控端
build\x64\Release\RdpSuite.exe          单文件演示包（client+server+relay）
build\x64\Release\common_tests.exe      公共库单元测试
build\x64\Release\ext_tests.exe         扩展模块单元测试
build\relay\relayd.exe                  Windows 中继
build\tools\netproxy.exe                弱网代理（测试用）
```

`build\x86\Release\` 下为对应的 32 位产物。

### 9.4 发行包

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package\package.ps1 -Version 1.0.0
```

生成 `release\1.0.0\`：

```text
release\1.0.0\
├── windows-x64\        RemoteDesktop.exe, RdpClient.exe, RdpServer.exe, remotedesktop.ini.example
├── windows-x86\        同上（32 位）
├── linux-amd64\        relayd, relay.example.json
├── linux-arm64\        relayd, relay.example.json
├── windows-relay\      relayd.exe, relay.example.json
├── 使用说明.txt
├── VERSION.txt
└── checksums.txt       全部文件的 SHA-256
```

打包脚本会剔除日志、证书、密钥与邀请文件，**发布包内不含任何凭据**。

### 9.5 测试

```powershell
.\build\x64\Release\common_tests.exe
.\build\x64\Release\ext_tests.exe
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target test
powershell -NoProfile -ExecutionPolicy Bypass -File tests\acceptance\relay_conformance.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tests\integration\run_e2e.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tests\security\run_security_tests.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\test\relay-smoke.ps1
```

弱网测试用 `build\tools\netproxy.exe` 在本机注入延迟/丢包/限速（**本机环回 + 注入**，不等同真实广域网）。

---

## 10. 目录结构

```text
├── common/          公共 C++ 库（协议 / 网络 / TLS / 日志 / XML / invitation / 路径 / 哈希 / 侧信道）
├── app/             统一客户端（单窗口，被控 + 主控）
├── client/          独立主控端（Win32 + OLE Viewer 宿主）
├── server/          独立被控端（Win32 + RDP 分享会话）
├── relay/           Go 中继（PROTO-1、配对、字节泵、TLS、令牌）
├── extensions/      白名单命令 / 下载 / 文件传输
├── tests/           集成 / 验收 / 安全 / 弱网脚本与代理
├── prototypes/      RDP COM 能力验证原型
├── scripts/         build（C++/Go）、package（发行包）、test（冒烟与矩阵）
├── tools/suite/     单文件打包器
├── README.md        本文件
└── build/           构建输出（不纳入版本库）
```

---

## 11. 安全设计

### 11.1 信任边界

- **中继不可信**：只拿到 `sha256(设备ID)` 前 8 字节，不接触明文 ID，不解析 invitation，不判断命令；
- **主控端输入全部不可信**：被控端对命令、路径、URL、PID 一律校验；
- **被控端用户是最终授权者**：连接要授权，控制要授权，控制权可撤销。

### 11.2 威胁与对策

| 威胁 | 对策 |
|---|---|
| 设备 ID 被猜测 / 泄露 | 长度 ≥8、字符集受限；日志脱敏；部署建议用随机生成的 ID |
| 未授权主控配对 | 必须 ID 匹配；无在线被控端直接拒绝；连接数上限 |
| 公网窃听 / 中间人 | TLS 1.2/1.3 + 预共享令牌 + 证书指纹固定（pin），不依赖公共 CA |
| 握手重放 / 资源占用 | 握手行 ≤512 字节、未配对连接 10 秒超时、pending 上限 32 |
| invitation 泄露 | 只在已配对的数据通道内传递；日志只记长度与哈希前 8 位 |
| 远程命令注入 | 白名单命令 ID + 参数化，不拼 shell 字符串；脚本名不含路径分隔符 |
| 文件路径穿越 | 相对路径规范化 + 基目录约束，拒绝绝对路径、`..`、保留名 |
| 下载篡改 | 仅 HTTPS、主机白名单、大小上限、SHA-256 校验、`.part` 原子改名 |
| 日志泄露 | 结构化脱敏，不落设备 ID/令牌/invitation/文件内容 |
| 断线残留授权 | 断开即清控制者、关隧道、释放 COM；进程退出有 5 秒看门狗 |

### 11.3 已知安全限制

1. 设备 ID 本身是「会合凭据」而非强认证，真正的内容认证由 RDP invitation 票据承担；ID 需妥善保管；
2. 令牌与证书指纹以明文保存在 INI / JSON 中，依赖文件系统权限保护；
3. 文件下载只校验 SHA-256，无数字签名；
4. 路径约束按字符串比较，未解析符号链接 / junction；
5. 中继未对错误设备 ID 做速率限制（小规模使用场景，列为后续增强）；
6. 内嵌中继为明文、无令牌，**只应在可信局域网使用**。

---

## 12. 验证状态（如实记录）

| 项目 | 环境 | 结果 |
|---|---|---|
| 构建（x64 / x86） | Windows 11 Home x64 + MSVC v143 | ✅ 通过（2026-12-07） |
| 公共库单元测试 | 同上 | ✅ 通过（2026-12-06 记录，本次未重跑） |
| 扩展模块单元测试 | 同上 | ✅ 通过（2026-12-06 记录，本次未重跑） |
| 中继单元测试 / 协议一致性 12 条 | 同上 | ✅ 通过（2026-12-06 记录，本次未重跑） |
| RDP 分享 / Viewer COM 能力 | Win11 x64 | ✅ 本机实测通过 |
| 主控 ↔ 被控完整闭环（看画面 + 键鼠） | Win11 主机 ↔ Win10 虚拟机（跨机，经中继） | ✅ 通过 |
| **公网双机远程控制** | 两台 Win11 经公网中继（TLS + 令牌 + 指纹固定） | ✅ 2026-12-07 实测通过 |
| 1 被控 : 2 主控 | 同一被控端两个主控实例 | ✅ 通过（同机双实例） |
| Win7 SP1 运行 | 无实机 | ⛔ NOT VERIFIED |
| 装机 PE 运行 | 无实机 | ⛔ NOT VERIFIED |
| x86 运行 | 无 32 位实机 | ⛔ NOT VERIFIED（构建通过） |
| 真实广域网弱网 | 仅本机代理注入 | ⛔ NOT VERIFIED |
| 高并发 / 压测 | 未做 | ⛔ NOT VERIFIED |

> 表中「构建通过」只代表编译链接成功，不代表目标系统可运行。

---

## 13. 已知限制

1. 客户端依赖 Windows RDP COM 组件，只能在 Windows 上运行；中继跨平台；
2. 同一 OS 会话只能有一个分享会话，因此**同机双实例自测**时观看方需要加 `--no-sharing`；
3. attendee 数量受 RDP 分享实现限制（`CreateInvitation` 的 attendee 上限，默认 5）；
4. 统一客户端暂未提供命令面板，侧信道能力目前通过独立客户端 `RdpClient.exe` 使用；
5. 中继为单进程内存态，重启后会话丢失，客户端会自动重连；
6. 未实现 P2P 打洞，所有跨网流量都经中继（中继需要足够带宽）；
7. 控制权快速切换存在极短竞态窗口，由被控端单线程 STA 串行化吸收。

---

## 14. 版本

| 项 | 值 |
|---|---|
| 项目版本 | **1.0.0** |
| 中继协议 | PROTO-1 **v1.0.4**（线格式自 v1.0.0 冻结） |
| 中继版本串 | `relayd 1.0.0 (PROTO-1)` |

第三方依赖：无。C++ 仅链接 Windows 系统库
（`ws2_32 user32 gdi32 comctl32 ole32 oleaut32 shell32 shlwapi advapi32 uxtheme comdlg32 version msimg32 winhttp`）；
Go 仅使用标准库。
