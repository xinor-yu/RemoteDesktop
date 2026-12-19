# Resume project description

Full, paste-ready versions are in [docs/resume/resume-project-zh.md](../resume/resume-project-zh.md)
(Chinese) and [docs/resume/resume-project-en.md](../resume/resume-project-en.md) (English).

---

## One-liner

> 跨网远程桌面系统：两台无公网 IP 的 Windows 机器，各跑一个 exe，经自建 Go 中继按设备 ID 会合即可互看互控；
> 观看与控制权分离、全局互斥。核心是「复用系统 RDP 做媒体层，自研协议做会合层」。

> Cross-network remote desktop: two Windows machines without public IPs rendezvous through a
> self-hosted Go relay by device ID to view and control each other — media layer reuses system RDP,
> rendezvous layer is a custom protocol.

---

## Resume bullet points (verified, safe to claim)

- 三端架构（Win32 主控 + 被控 + Go 中继），约 3.2 万行；复用 Windows RDP 分享 COM，不自研编解码。
- 自研 PROTO-1 会合协议 + 零依赖 Go 中继（纯标准库）：按设备 ID 配对后 TCP 字节透明转发，1 被控 : N 主控；
  会话表以 `sha256(key)` 前 8 字节索引。
- 结构化解析 invitation XML 并把端点改写为 `127.0.0.1`，本机代理导入中继隧道，重解析自校验。
- TLS 1.2/1.3 + 预共享令牌（常量时间比较）+ 证书指纹固定；令牌 take-once、配对 exactly-once。
- `/MT` 静态 CRT 免安装、纯 Win32、内嵌 relayd（SHA-256 校验）、`k=v` 脱敏日志、弱网注入工具 + 自动化验收脚本。

**实测结果：** 公网双机（TLS+令牌+指纹）跨网互看互控通过；1 被控 : 2 主控通过；公共库 255 断言、
扩展 191 断言、Go 中继 5 包全绿。

---

## Do not claim

- 侧信道「端到端可用」（受虚拟通道平台限制，主控端默认禁用）。
- 文件传输 / 录屏 / 双屏 / 文件映射（0 代码或端到端不通）。
- Win7 / 32 位实机支持（仅编译通过）。

The "active disclosure" paragraph (what to say when asked about completeness) is in the full resume
documents and is strongly recommended — honesty about the side-channel limitation is more valuable
than claiming everything works.
