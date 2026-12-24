# 低内存内核实验档位

当前应用的默认内核仍是完整协议注册表。为了测量协议注册和初始化对常驻内存的影响，构建脚本提供一个可回退的精简档位。

```bash
CORE_PROFILE=minimal bash core/scripts/build-libsingbox-ohos.sh
```

精简档位保留以下出站类型：

- Shadowsocks
- VMess
- VLESS
- Trojan
- Hysteria2
- TUIC
- HTTP
- SOCKS

同时保留 TUN、混合入站、手动选择组、自动测速组、TCP/UDP/TLS DNS、本地 DNS、Clash API 和 V2Ray WS/gRPC/HTTP/HTTPUpgrade/QUIC 传输。

精简档位移除 SSH、Snell、ShadowTLS、AnyTLS、WireGuard、旧 Hysteria 及 DHCP/FakeIP DNS 注册。它是 A/B 测试档位，不会自动成为发布默认值。使用包含被移除类型的节点时，配置会在内核启动阶段报未知类型。

## 测量口径

两次测试必须使用同一台设备、同一份订阅、同一个节点、同样的 TUN 地址和相同的网络负载。分别记录 VPN 扩展进程和 UI 进程的 PSS，并记录空闲 10 分钟与持续转发 10 分钟的功耗。只比较 HAP 内嵌的 `.so` 不足以判断运行时内存。

如果精简档位只减少包体大小而没有降低 VPN 扩展 PSS，下一步应测试 `system` TUN 栈或继续保留 sing-box，不应直接重写 C++ 协议内核。
