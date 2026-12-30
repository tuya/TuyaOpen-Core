# TuyaOpen Core

[English](README.md) | 简体中文

TuyaOpen Core 是一个 C SDK 库，可在保留现有 OS 和厂商 SDK 的基础上，通过轻量平台适配层为设备工程接入涂鸦云能力。[完整的 TuyaOpen 框架](https://github.com/tuya/TuyaOpen)则为新产品提供更全面、可直接构建的开发环境。

## 能力

| API | 能力简介 |
| --- | --- |
| [IoT](https://tuyaopen.ai/docs/tuyaopen-core/iot-api) | 设备激活、认证、数据点、云端控制和 OTA。 |
| [AI Agent](https://tuyaopen.ai/docs/tuyaopen-core/agent-api) | 云端语音和文本对话，可选 MCP 能力。 |
| [P2P](https://tuyaopen.ai/docs/tuyaopen-core/p2p-api) | 点对点音视频，可选本地存储。 |

## 架构

应用按需调用各项能力。Core 负责提供涂鸦云连接能力，并通过平台适配层使用现有系统服务。

~~~mermaid
flowchart TB
    App[设备应用] --> Core[TuyaOpen Core]
    Core --> IoT[IoT]
    Core --> AI[AI Agent]
    Core --> P2P[P2P]
    IoT --> Cloud[涂鸦云]
    AI --> Cloud
    P2P --> Cloud
    Core --> Port[平台适配层]
    Port --> OS[现有 OS / 厂商 SDK]
~~~

## 平台适配现状

| 平台 | 本仓库现状 |
| --- | --- |
| Linux / POSIX | 已有端口实现：[port/linux](port/linux)。 |
| ESP-IDF | 已有端口实现：[port/esp-idf](port/esp-idf)。 |
| TuyaOpen / TuyaOS | 提供共享契约和操作适配器：[port/tuyaopen](port/tuyaopen)。 |
| 其他平台 | 可通过实现平台契约新增端口。 |

## 资源占用汇总

数据取自 ESP32-S3 的 `iot_demo`（BLE 配网 + MQTT + DP，P2P/AI 未启用）和 Linux 侧逐笔统计：

| 指标 | 数值 | 口径 |
|---|---:|---|
| Flash：core+port（不含 mbedtls/cJSON） | 140,272 B（≈137 KiB） | ESP32 ELF/map |
| Flash：core+port + 平台 mbedtls/cJSON | 265,026 B（≈259 KiB） | ESP32 上限 |
| 静态 RAM：core+port（`.data+.bss`） | 2,043 B | ESP32 |
| 动态：core 自身（稳态 / 峰值） | 21,582 / 49,577 B（≈21 / 48 KiB） | Linux 逐笔，已扣除 Linux 特有 KV/littlefs |
| 动态：ESP32 整机堆（稳态 / 峰值） | 237,448 / 250,748 B（≈232 / 245 KiB） | 含 WiFi/BLE/平台 mbedtls |

- ESP32 整机堆构成：WiFi 驱动 ≈49 KB、BLE 栈 ≈72 KB、core 云路径 ≈49 KB、线程栈 27.6 KB。
- Flash / 静态 RAM 以 ESP32 为准；Linux（x86-64）只用于模块归属，绝对值不可比。
- 动态内存随场景变化（OTA、断线重连、P2P/AI 会更高）。

上表数据发布于 [9e47ac3](https://github.com/tuya/tuyaopen-core/commit/9e47ac3baf297fe0826a2e5963baa621336dca02)，早于本次 DP 上报改动。
异步上报会为每个选中的通道保留一份数据副本。默认队列上限为 MQTT 32 条、LAN 16 条、BLE 16 条，队列项按需分配。
每个 LAN TCP 连接还会按需缓存未发完的帧，含队列管理信息最多 8 KiB。积压超过上限时，服务会关闭该连接。
评估设备内存时，建议使用实际业务报文，在弱网和断线重连场景下测量堆内存峰值。

## 快速开始

克隆仓库并初始化子模块：

~~~sh
git clone https://github.com/tuya/tuyaopen-core.git tuyaopen-core
cd tuyaopen-core
git submodule update --init --recursive
~~~

然后根据平台或集成方式阅读指南：

- [Linux 快速入门](https://tuyaopen.ai/docs/tuyaopen-core/linux-quick-start)
- [ESP-IDF 快速入门](https://tuyaopen.ai/docs/tuyaopen-core/esp-idf-quick-start)
- [集成到现有工程](https://tuyaopen.ai/docs/tuyaopen-core/add-to-project)
- [移植到其他平台](https://tuyaopen.ai/docs/tuyaopen-core/port-to-platform)

查看 Linux 示例及其使用文档：

[示例总览](examples/linux/README_zh.md) · [IoT](examples/linux/iot_demo/README_zh.md) · [AI Agent](examples/linux/agent_demo/README_zh.md) · [P2P](examples/linux/p2p_demo/README_zh.md)

## 仓库目录

~~~text
tuyaopen-core/
├── agent-core/          # AI Agent 对话服务与 MCP 支持。
├── iot-core/            # 云连接、设备管理和 IoT 服务。
├── p2p-core/            # P2P 音视频和媒体服务。
├── examples/            # 示例应用。
│   └── linux/           # Linux 示例工程。
│       ├── iot_demo/    # IoT 设备上云。
│       ├── agent_demo/  # AI 对话。
│       ├── p2p_demo/    # P2P 音视频。
│       └── components/  # 示例共享组件。
├── port/                # 平台适配与操作契约。
│   ├── linux/           # Linux/POSIX 平台适配。
│   ├── esp-idf/         # ESP-IDF/FreeRTOS 平台适配。
│   └── tuyaopen/        # TuyaOpen 操作适配与共享契约。
├── third_party/         # 外部库子模块。
├── cmake/               # CMake 构建选项。
├── CMakeLists.txt       # ESP-IDF 组件入口。
├── tuyaopen-core.cmake  # 普通 CMake 集成入口。
├── Kconfig              # 统一功能配置入口。
└── Kconfig.projbuild    # ESP-IDF 菜单配置入口。
~~~

## 文档与社区

查看 [TuyaOpen Core 文档](https://tuyaopen.ai/docs/tuyaopen-core/overview)，在 [TuyaOpen 论坛](https://forum-tuyaopen.discourse.group/)提问，或加入 [TuyaOpen Discord](https://discord.com/invite/yPPShSTttG)。

欢迎通过 [GitHub 仓库](https://github.com/tuya/tuyaopen-core)反馈问题和参与贡献。
