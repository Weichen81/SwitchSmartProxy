# SwitchSmartProxy v0.1

Native C++20 Win32 Akamai CDN download accelerator for **Nintendo Switch 1 & Nintendo Switch 2** (`*.d4c.nintendo.net` & `*.d4c.srv.nintendo.net`).

一款基于原生 C++20 / Win32 编写的 **任天堂 Switch 1 & Switch 2** 游戏下载加速器（单文件、零依赖、免安装）。

---

## Features / 核心特性

- **Switch 1 & Switch 2 Dual Support / 双世代全支持**
  - Simultaneously accelerates Switch 1 (`*.d4c.nintendo.net` → `a1822.d.akamai.net`) and Switch 2 (`*.d4c.srv.nintendo.net` → `a1837.d.akamai.net`), while tunneling eShop login, connectivity tests (`ctest`), and online play directly with zero certificate issues.
- **Global DoH + EDNS Client Subnet (ECS) Auto-Discovery / 全球节点实时采集**
  - Automatically harvests live Nintendo Akamai edge IPs across Hong Kong, Taiwan, Japan, Korea, Singapore, Mainland China, and US via DoH+ECS and benchmarks them concurrently with real TLS 1.2 SNI handshakes.
- **3 Flexible Acceleration Modes / 三种加速模式自由切换**
  1. **Proxy `:8080` Only (Default)** — Native Switch HTTP/HTTPS proxy (`CONNECT` tunnel). Zero PC DNS changes, coexists cleanly with `XboxSmartProxy`.
  2. **Smart DNS (Direct, UDP `:53`)** — Returns the fastest Akamai edge IP directly to Switch (TTL 30s). Downloads go straight from Akamai to Switch with zero PC bandwidth relay.
  3. **DNS `:53` + TLS-SNI `:443` Relay** — Transparent L4 TLS-SNI routing (zero decryption) with real-time 60s speed chart, Top-3 concurrent load balancing, and automatic failover.
- **Top-3 Multi-Node Load Balancing & Throttle Auto-Switch / 并发分流与掉速自动切换**
  - Automatically distributes Switch's concurrent HTTPS connections across the Top-3 fastest edges and demotes throttled nodes (`< 1.0 MB/s`) for 90s.
- **Region Preference & Pinning / 地区偏好与节点锁定**
  - Choose `Auto`, `HK`, `JP`, `KR`, `TW`, `SG`, or `US`, or double-click any node in the leaderboard to pin it.
- **Clean High-DPI Fluent UI (中文 / EN)**
  - Real-time 60-second speed graph, live activity log, one-click Windows Firewall rule helper, and system tray support.

---

## Quick Start / 快速使用

1. Download **`SwitchSmartProxy.exe`** from [Releases](../../releases) and run it (requests UAC automatically and auto-configures Windows Firewall rules for TCP 8080 / UDP 53 / TCP 443 on launch).
2. Configure your **Nintendo Switch 1 or Switch 2**:
   - **Option A — HTTP Proxy (Recommended / 推荐)**:
     - Switch **Internet Settings → Proxy Settings → ON** → Server: `<Your PC LAN IP>`, Port: `8080`.
   - **Option B — Smart DNS Direct / DNS+SNI Mode**:
     - Select `Mode: Smart DNS (Direct)` or `Mode: DNS + SNI Relay` in SwitchSmartProxy.
     - On Switch: **Proxy Settings → OFF**, **DNS Settings → Manual**, Primary DNS: `<Your PC LAN IP>`.

---

## Build from Source / 从源码编译

Requires [LLVM-MinGW UCRT 64-bit](https://github.com/mstorsjo/llvm-mingw) (`clang++` + `llvm-windres`):

```bat
build.bat
```

Zero external libraries — links only standard Windows SDK libraries (`ws2_32`, `winhttp`, `comctl32`, `gdi32`, `shell32`, `advapi32`, `iphlpapi`, `dwmapi`, `uxtheme`).
