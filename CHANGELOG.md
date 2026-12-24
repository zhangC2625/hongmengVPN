# 更新日志（CHANGELOG）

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
