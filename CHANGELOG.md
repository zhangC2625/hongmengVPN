# 更新日志（CHANGELOG）

## v1.1.0（2026-12-28）— HarmonyOS 6.0 (API 20) 适配、低功耗改造、IPv6/TCP 修复与防跳点体检

### 适配与低功耗
- **兼容 HarmonyOS 6.0.0（API 20）**（`build-profile.json5`）：`compatibleSdkVersion` 调整为 `6.0.0(20)`（`targetSdkVersion` 保持 `6.1.1(24)`）。
- **API < 22 逐 socket `protect(fd)` 回退**（`core_cpp/include/native_core.h`、`core_cpp/src/{config.*,core_api.cpp,transport.cpp,hysteria2_client.cpp,reactor.cpp}`、`entry/src/main/cpp/napi_init.cpp`、`CoreManager.ets`、`VpnExtAbility.ets`）：API ≥ 22 优先使用进程级 `protectProcessNet()`（零回调开销），API 20/21 或不可用时自动回退至逐 socket `protect(fd)`；停止前解除回调防止等待线程卡死。
- **后台保活 API 守卫**（`KeepAliveManager.ets`）：按 `sdkApiVersion >= 21` 区分 `ContinuousTaskRequest`/`MODE_TASK_KEEPING` 与旧版 `BackgroundMode.TASK_KEEPING`，看门狗间隔放宽为前台 60s / 后台 300s。
- **消除短周期轮询与无效重连**：
  - `reactor.cpp` 移除全部短超时 `select()` 轮询，改为事件驱动 `poll(..., 60000)` 并补齐退出路径 `signalFd`；活跃态 `epoll_wait` 上限由 `1s` 放宽至 `5s`；
  - `VpnExtAbility.ets` 在 `native-cpp` 内核下跳过 `TrafficStream` WebSocket 轮询，避免每 10s 无效重连唤醒。

### 修复（IPv6 与 TCP/HTTP 伪装节点）
- **IPv6 字面量与双栈回退**（`core_cpp/src/{config.*,transport.cpp,hysteria2_client.cpp,core_api.cpp,reactor.cpp}`、`ConfigBuilder.ets`、`ProfileEdit.ets`、`LatencyTester.ets`）：
  - 新增 `stripIpv6Brackets()` / `isIpLiteral()` / `formatHostHeader()`，统一剥离 `[240e:...]` 方括号并修复 `parseDnsServer()`、`buildDnsServer()`、`dnsHostOf()`、`parseHttpUrl()`、`runUrlProbe()`、`remoteDns` 覆盖对 IPv6 的解析缺陷；
  - `transport.cpp` / `core_api.cpp` 不再将 IP 字面量传入 `mbedtls_ssl_set_hostname()`；WS/HTTP/探针的 `Host:` 头对裸 IPv6 自动补方括号；
  - `LatencyTester.tcpPingOnce()` 与 `Hysteria2Client` 在双栈域名返回多地址时支持路由不可达自动回退另一地址族。
- **TCP/HTTP 伪装兼容**（`Profile.ets`、`SubscriptionLayers.ets`、`Backup.ets`、`Subscription.ets`、`LinkParser.ets`、`ConfigBuilder.ets`）：
  - 新增 `httpMethod` 字段并纳入身份指纹与备份白名单，透传 `transport.http.method`；
  - Clash YAML 支持 `network: tcp`（或省略 `network`）搭配 `http-opts`；`vmess://` 的 `net=tcp&type=http` 默认使用 `GET`。

### 防跳点加固与诊断
- **消除 WS/HTTP 重复请求头**（`core_cpp/src/transport.cpp`）：`wsHandshake()` 与 `httpHandshake()` 改用大小写不敏感去重，并移除 `httpHandshake()` 硬编码的 `Accept-Encoding` 与 `Pragma` 头。
- **混淆体检日志与状态页提示**（`VpnExtAbility.ets`、`ToolsPage.ets`）：连接时打印脱敏体检日志 `[vpn] 混淆体检: ...`，底栏「状态」页展示传输/端口/混淆目标/UA 状态及跳点风险标签（缺 `Host`、缺 `UA`、非常规端口、`UDP/QUIC`、裸 `TCP`、`HTTP-POST`）。
- **DNS 分流一致性**（`core_cpp/src/reactor.cpp`）：`onTcpAccept` 的 `bypassLan` 判定补齐 `!isDns &&`，与 UDP 保持一致。

### 真机实测摘要
- **HarmonyOS 6.0.0.130（SP25 / API 22，蜂窝 `rmnet0` & Wi-Fi `wlan0`）**：
  - 460 MB 下载捕获率 **`97.38%`**，静默期 `:vpn` CPU **`1.88%`**（单核），总 PSS **20.3–20.8 MB**（`ark ts heap` **4.4 MB**）；
  - 视频会话（`T0 → 11:20:40`）：`rmnet0` RX `+7.40 MB` vs `vpn-tun` RX `+7.31 MB`（**98.74%**），`Icmp6InDestUnreachs = 12,451`，第三方应用 **0 条 IPv4/IPv6 绕过**（仅系统特权 UID `1001`/`7008`/`7023` 与 `rmnet_ims00` 硬豁免）。

---

## 2026-12-24 — 严格全混淆 + IPv6 零泄漏修复 + 保活与安全加固

本版基于纯 C/C++ 原生内核（`libnativecore.so`，零 Go、零 OpenSSL，stripped 约 **1.1 MB**，Release 未签名 HAP 约 **3.2 MB**），在 HarmonyOS 7.0.130 真机上完成多应用与长时运行闭环验证。

### 修复（关键）
- **彻底修复 HarmonyOS 7.0.130 蜂窝网络 IPv6 绕过 VPN 泄漏**（[VpnExtAbility.ets](entry/src/main/ets/vpnext/VpnExtAbility.ets)）：
  - 根因定位：对比反汇编确认 `hasGateway: false` 时 `gateway.address` 传 `"::"` 或 `"0.0.0.0"` 会导致 `netsysnative` 拒绝/忽略 IPv6 路由；同时 `::/0` 及包含 `fe80::/10`、`ff00::/8` 的 `8000::/1` 均无法进入 `/proc/net/ipv6_route`。
  - 修复方案：将 `hasGateway: false` 时的 `gateway.address` 统一改为空串 `""`，改用避开 `fc00::/7`（ULA）、`fe80::/10`（link-local）、`ff00::/8`（组播）的 **8 段非默认 IPv6 补集前缀**（`::/1`、`8000::/2`、`c000::/3`、`e000::/4`、`f000::/5`、`f800::/6`、`fe00::/9`、`fec0::/10`）+ `v4Dns/32` + `fdfe:dcba:9876::2/128`，补齐 IPv6 DNS `fdfe:dcba:9876::2`，并显式设置 `isBlocking: false`。
  - 配合原生内核 `ipv6Enabled=false` 时的 `AAAA` 空 `NOERROR` 与 `ICMPv6 Unreachable`（Type 1, Code 1）即时回包，使抖音、番茄小说、淘宝、微信等应用无等待回退到 IPv4 并全量经 `vpn-tun` 走混淆代理。
- **修复混淆路径流量探测误判**（`core_cpp/src/config.*`、`traffic_probe.*`、`transport.cpp`、`hysteria2_client.cpp`）：
  - 新增 `OutboundConfig::explicitObfsHost()` 与共享分类函数 `classifyOutbound()`，不再回退匹配 `server` 字段，避免无显式混淆的节点被误计为已走混淆。
- **修复订阅 URL 导入丢失 `User-Agent`**（`model/SubscriptionLayers.ets`、`core/Backup.ets`）：
  - 将 `'userAgent'` 加入 `IDENTITY_FIELDS` 与备份字段清单，对齐本地 YAML/JSON 导入链路。
- **修复删除配置时残留孤立节点**（`pages/Index.ets`）：
  - `deleteSubscription()` 删除配置前调用 `SubscriptionRepository.clearSubscriptionNodes(url)` 并清理失效的 `activeConfigUrl` / `selectedId`。
- **修复应用事务回执被协调器拒绝**（`entryability/EntryAbility.ets`、`pages/Index.ets`）：
  - 调整 `vpnAppliedRevision` 与 `vpnApplySessionId` 写入顺序（先于触发 `@Watch` 的 `vpnApplyOperationId`），并静默忽略重复 `applied` 回执。

### 新增与优化
- **严格全混淆模式（`strictAllObfs`，默认开启）**：
  - 强制 `global` 模式、关闭 `bypassLan`、忽略分应用排除并跳过 Geo/规则集与 `cache.db` 加载以降低内存；设置页增加开关，状态页探测卡片展示当前节点传输类型与混淆目标摘要。
- **节点级 `User-Agent` 全链路支持**：
  - 支持从 Clash YAML（`ws-opts`/`http-opts`）、sing-box JSON（`ws`/`http`/`httpupgrade`）及节点编辑页读取、保存和注入 `User-Agent` 请求头。
- **后台保活与进程防退**：
  - `KeepAliveManager` 在具备 `ohos.permission.KEEP_BACKGROUND_RUNNING_SYSTEM` ACL（如自签/HoKit）时使用 `MODE_TASK_KEEPING` + `SUBMODE_NORMAL_NOTIFICATION` 并带退避重挂；
  - `EntryAbility` 与 `VpnExtAbility` 建立 `connectServiceExtensionAbility` + `rpc.RemoteObject`（`VpnBinder`）双向绑定（`bindOnly: true` 保护，解绑不会误断 VPN）；
  - `TunReactor::start()` 增加 `SIGPIPE` 忽略（`::signal(SIGPIPE, SIG_IGN)`）。
- **安全加固**：
  - 新增 `core/DisconnectToken.ets`（128 位 CSPRNG 断开令牌，常量时间校验）保护通知栏断开 Intent；
  - 默认探测地址升级为 `https://cp.cloudflare.com/generate_204`，`core_cpp` 新增基于 mbedTLS 自定义 BIO 的 HTTPS 探测交换。
- **仓库卫生**：
  - 移除远程旧版本误传的含本机签名密码的 `build-profile.json5`、私有节点 YAML 及旧签名 HAP；`.gitignore` 扩展屏蔽个人节点模板文件。

### 真机实测数据（HarmonyOS 7.0.130，连续运行 1 小时 14 分钟）
- **IPv6 路由表**：9 条 `vpn-tun` 路由（8 段补集前缀 + DNS6 `/128`）全部生效。
- **流量捕获率**（`vpn-tun` / `rmnet0` 累计增量）：下行 **+171.57 MB / +175.61 MB（97.70%）**，上行 **+25.60 MB / +29.31 MB（87.35%）**；差额为外层包头、弱网重传及系统通道。
- **分应用连接审计**：抖音、番茄小说、微信等第三方应用 **0 条 IPv4/IPv6 绕过**，`:vpn` 出站连接 100% 指向代理端口并按配置注入 `Host` / `User-Agent` 混淆。隧道外仅剩系统特权 UID（如 `1001`、`7008`）与 VoLTE 信令（`rmnet_ims00`）。
- **稳定性与内存**：全程未断连未重启；`:vpn` 进程 PSS **26.0 MB**（`native heap` **9.0 MB**），UI 进程 **67.5 MB**，`ProtectFromVpn` fd 稳定在 **54–79**。

### 历史记录
更早版本的详细开发记录见 [CHANGES.md](CHANGES.md)。
