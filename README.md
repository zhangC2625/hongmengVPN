# ylsVPN (HarmonyOS 纯 C/C++ 原生 VPN 客户端)

基于 **纯 C/C++ 原生内核（`libnativecore.so`，零 Go 依赖）** 的 HarmonyOS NEXT（Stage 模型）轻量 VPN 客户端，主打 **小体积、低内存、低功耗**，并内置 **混淆路径流量探测（跨会话累计）**、**进程内存与 CPU 窗口** 和 **本地 Clash YAML / JSON 导入**。

> 参考 [NekoBoxForAndroid](https://github.com/MatsuriDayo/NekoBoxForAndroid) 与 [NekoBox4Harmony](https://github.com/xiaoli8571/NekoBox4Harmony) 架构，已移除 Go `sing-box` 运行时与补丁链，核心内核 `.so`（含 Hysteria2/QUIC 与 mbedTLS HTTPS 探测）stripped 约 **1.1 MB**，Release HAP 约 **3.2 MB**（真机 `:vpn` 进程长期运行约 **26 MB** PSS）。

> 最新变更详见 [CHANGELOG.md](CHANGELOG.md)（2026-12-24 已真机实测修复 HarmonyOS 7.0.130 蜂窝 IPv6 绕过泄漏，第三方应用实现 IPv4/IPv6 零绕过全量进隧道）。

## 核心特性

- **纯 C/C++ 轻量内核（零 Go 编译）**：
  - 用户态 TCP/IP 协议栈：[`lwIP 2.2.1`](core_cpp/third_party/lwip)（`NO_SYS=1`，单线程 `epoll` + `eventfd`，空闲长休眠降低唤醒功耗）
  - 加密与 TLS：[`mbedTLS 3.6.3`](core_cpp/third_party/mbedtls)（TLS 1.2/1.3、AES-128-GCM/ECB、ChaCha20-Poly1305、SHA-256、X.509）
  - QUIC 与 HTTP/3：[`picoquic`](core_cpp/third_party/picoquic) + [`picotls`](core_cpp/third_party/picotls)（复用 `mbedTLS` 后端，零 OpenSSL，支持 BBR 拥塞控制与 RFC 9221 Datagram）
  - 协议支持：**VMess AEAD**（`alter_id=0`，`auto` / `aes-128-gcm` / `chacha20-poly1305` / `none`，TCP + UDP，含完整 SHAKE128 长度混淆）、**Hysteria2**（QUIC v1 + HTTP/3 `POST /auth` 认证、TCP 流复用、UDP Datagram 分片与重组、`skip-cert-verify` 及可选 Salamander BLAKE2b-256 混淆）
  - 传输层：**WebSocket**（RFC 6455，自定义 `Host` / `path` / `User-Agent`）、**HTTP**（`POST`，chunked 解码 + 自定义请求头）、**TCP + TLS**（SNI / `insecure`）
  - 资源控制：默认 `udp_timeout=2m`、`udp_nat_max=256`，私网直连，组播丢弃，无日志文件输出
- **混淆路径流量探测（跨重连 / 重启累计）**：
  - 在出站套接字层按关键字（如 `tms.dingtalk.com` 或 `dingding`）匹配节点 `Host` / `path` / `User-Agent` / `SNI`
  - 分别统计 **走混淆路径**、**未走混淆**、**直连流量**（含本次会话与累计总计）
  - 通过 Preferences（`obfs_traffic_history`）按增量持久化合并，支持随时修改关键字或一键清零
  - *注：口径为套接字实际收发字节，不含 IP/TCP 包头和弱网重传，通常比运营商账单偏低约 3%~10%。*
- **内存与内核 CPU 窗口（「状态」页）**：
  - 同时展示 **UI 进程内存（PSS）**、**:vpn 内核进程内存（PSS/RSS）**、**活跃连接数**、**内核 CPU 占用** 与当前内核后端标识
- **配置管理与本地导入（「配置」页）**：
  - 支持导入 **本地 Clash YAML（`.yaml` / `.yml` / `.txt`）**、**sing-box JSON**、分享链接和订阅 URL（自动剥离 UTF-8 BOM）
  - 本地文件自动归档到「配置」页（`local://<name>`），支持勾选切换首页节点集、同名重导覆盖、删除与清空节点
- **体验与日志**：
  - **手动测速绝不打乱节点顺序**（手动模式下保持原始/导入顺序）
  - 日志默认关闭；开启后**仅记录连接与内核问题**（自动过滤通知失败、Geo、规则集等非连接噪声）

## 目录结构

```text
core_cpp/                     纯 C/C++ 内核工程 (CMake)
  ├── include/native_core.h   内核 C ABI（兼容生命周期/校验/测速 + 流量探测 + 内存统计）
  ├── src/                    epoll+lwIP reactor、VMess AEAD、WS/HTTP/TLS、流量探测、内存读取
  ├── tests/host_test.cpp     主机 C++ 单元测试
  └── third_party/            裁剪后的 lwIP 2.2.1 与 mbedTLS 3.6.3
entry/
  ├── libs/arm64-v8a/         预编产物 libnativecore.so (~720 KB) 与头文件
  ├── src/main/cpp/           NAPI 桥接层 (libentry.so，含自动退出的有界线程池)
  └── src/main/ets/           HarmonyOS ArkTS UI 与 VpnExtensionAbility
```

## 从源码构建

### 1. 构建纯 C/C++ 内核（可选，仓库已包含预编 `libnativecore.so`）

环境：macOS/Linux + DevEco Studio 自带 OpenHarmony Native SDK（`cmake`、`ninja`、`clang-15`）。**无需 Go。**

```bash
NATIVE="/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony/native"
"$NATIVE/build-tools/cmake/bin/cmake" -S core_cpp -B build-nativecore -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NATIVE/build/cmake/ohos.toolchain.cmake" \
  -DOHOS_ARCH=arm64-v8a -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_MAKE_PROGRAM="$NATIVE/build-tools/cmake/bin/ninja"
"$NATIVE/build-tools/cmake/bin/cmake" --build build-nativecore --target nativecore
"$NATIVE/llvm/bin/llvm-strip" --strip-all \
  -o entry/libs/arm64-v8a/libnativecore.so build-nativecore/libnativecore.so
```

### 2. 构建 HAP 安装包

仓库内的 `build-profile.json5` 应保持无签名配置（`signingConfigs: []`）；构建后可在 DevEco Studio 中配置你自己的签名证书安装到真机。

```bash
DEVECO_SDK_HOME="/Applications/DevEco-Studio.app/Contents/sdk" \
JAVA_HOME="/Applications/DevEco-Studio.app/Contents/jbr/Contents/Home" \
PATH="/Applications/DevEco-Studio.app/Contents/jbr/Contents/Home/bin:/Applications/DevEco-Studio.app/Contents/tools/node/bin:/Applications/DevEco-Studio.app/Contents/tools/hvigor/bin:$PATH" \
hvigorw --mode module -p product=default -p buildMode=release assembleHap --no-daemon
```

产物位于 `entry/build/default/outputs/default/`。

## 开源组件与许可

- **`lwIP 2.2.1`**：BSD-3-Clause
- **`mbedTLS 3.6.3`**：Apache-2.0
- **`picoquic` / `picotls`**：MIT
- UI 壳层与历史代码源自 **NekoBoxForAndroid / NekoBox4Harmony**（GPL-3.0）。因此本仓库整体建议按 **GPL-3.0** 分发，请在使用与二次分发时遵守对应许可证条款。

## 安全提示

- 严禁将个人节点配置（如 `yls-vmess-ws-lan*.yaml` / `*.json`）、订阅链接、签名证书（`.p12` / `.cer` / `.p7b`）或包含 `signingConfigs` 密码的 `build-profile.json5` 提交至公开仓库。
