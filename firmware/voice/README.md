# Waveshare 1.75C 本地 Voice 固件

手表使用同一套采集、播放和设置，通过 BLE 或 Wi‑Fi QUIC 接入 Windows Voice。双麦以 48 kHz、24 位采集，板端在 Opus 编码前做 Wiener 降噪，电脑负责降采样和转写。手表支持自动转写、按键采集和可选朗读。上游版本记录在 `UPSTREAM_REVISION`，许可证随源码保留。

从仓库根目录，在 ESP-IDF 6.1.1 环境下构建：

```powershell
.\tools\build-agent.ps1 -Target VoiceFirmware
```

产物为 `firmware/voice/esp32/build/voice-watch.bin`，电脑端项目位于 `voice/`。首次从旧项目名迁移时通过 USB 更新，沿用原分区布局和 NVS 设置。现有 OTA 会检查镜像的项目名。

固件可以独立构建。自动转写需要支持 VAD 授权和音频帧序号的 Windows Voice。运行 `voice.exe BLE` 会复用已经运行的本机转发，或使用装有 Bleak 的 Python 启动转发。首次配对依照手表提示操作，后续连接使用 Windows 已保存的配对。Voice 会重启意外退出的转发进程，并在退出时关闭它自己启动的进程。

可以用 `VOICE_BLE_PYTHON` 指定 Python 程序。默认会查找 ESP-IDF 的 Python 环境和系统 PATH。扫描不到广播时，转发可复用 Windows 中唯一一块已配对的 `S3-Voice`。如果有多块同名手表，用 `VOICE_BLE_DEVICE` 指定地址。转发的 Python 依赖列在 `voice/tools/requirements-ble.txt`。

本地 Voice 配置默认启用 `CONFIG_VOICE_UI_TELEMETRY`。串口启动日志显示 LVGL 版本，主页每约 5 秒汇总动画帧率、绘制和差异比较的平均与峰值耗时、提交刷新面积。面板传输和语音链路继续各自记录统计。

## Windows 构建与构建遥测

从仓库根目录运行。GCC 使用 `firmware/voice/esp32/build/`，Clang 使用 `firmware/voice/esp32/build-clang/`，首次创建时默认对固件启用 `-Oz`。两个构建共用工程的 `managed_components` 缓存，请顺序执行。

```powershell
.\tools\build-agent.ps1 -Target VoiceFirmware
.\tools\build-agent.ps1 -Target VoiceFirmware -FirmwareToolchain Clang
```

每次实际构建都会在对应的输出目录写入 `firmware-build-telemetry-*.json`。报告包含编译器、C 库、耗时、诊断分类、镜像大小、SHA-256、OTA 分区余量、内部 RAM 占用和 Flash 排名。排名沿用链接器归属，共享字符串池可能集中计入一个目标文件，池大小在链接统计中另行列出。分区检查拒绝的镜像会标记为 `partition_overflow`，只适合部分分区的镜像会标记为 `partial_partition_fit`。构建日志和遥测保存在本机。

## VS Code 构建、串口和断点调试

用 VS Code 打开仓库根目录的 [Voice Firmware.code-workspace](../../Voice%20Firmware.code-workspace)。工作区使用本机 EIM 安装的 ESP-IDF 6.1.1（`D:\esp\v6.1.1\esp-idf`）和 `esp32s3` 目标。扩展提示选择版本时，在命令面板运行 `ESP-IDF: Select Current ESP-IDF Version` 并选择 6.1.1。

1. **构建**。按 `Ctrl+Shift+B` 运行仓库的 `build-agent.ps1 -Target VoiceFirmware`。C/C++ 扩展用 `build/compile_commands.json` 做源码跳转和补全。
2. **串口日志**。用支持数据的 USB-C 线连接手表。在命令面板运行 `ESP-IDF: Select Port to Use`，选择设备管理器显示的手表 COM 口，再运行 `ESP-IDF: Monitor Device`。监视器以固件配置的 115200 baud 打开串口，启动监视时跳过复位。按 `Ctrl+]` 退出。
3. **断点**。确认板上启动的镜像与本地 `build/voice-watch.elf` 对应。可把启动日志中的 `ELF file SHA256` 前缀与 `Get-FileHash build/voice-watch.elf` 的结果对照。选中 `Voice firmware: USB JTAG (reset to app_main)` 后按 `F5`。扩展通过板载 USB JTAG 启动 OpenOCD 和 Xtensa GDB，复位并停在 `app_main`。工作区使用硬件断点，避免调试时改写 Flash。GCC 构建使用 `-O2`，有些局部变量会被优化掉，单步也可能跳行。

命令面板里的 `ESP-IDF: Open ESP-IDF Terminal` 会打开已加载工具链的终端。可用 `ESP-IDF: Doctor Command` 核对扩展使用的 IDF 路径、目标和工具链。

查看固件占用时，在命令面板运行 `ESP-IDF: Size Analysis of the Binaries`，或从 ESP-IDF Explorer 的 `Commands → Advanced → ESP-IDF Size` 打开图形报告。报告读取本地 `build/voice-watch.map`，按内存区域、静态库和目标文件显示链接占用。展开 `Device Partition Explorer`，选好串口后点刷新，可查看本地构建的 Flash 分区布局和 OTA 槽大小。 [应用大小分析](https://docs.espressif.com/projects/vscode-esp-idf-extension/en/latest/additionalfeatures/application-size-analysis.html) · [分区浏览器](https://docs.espressif.com/projects/vscode-esp-idf-extension/en/latest/additionalfeatures/device-partition-explorer.html)

查看手表运行时内存时，在串口监视器查找 `heap`、`min`、`dma_max` 和 `psram`，分别表示内部堆余量、历史最低内部堆余量、最大 DMA 可用块和 PSRAM 余量。按任务统计 CPU 时间和栈余量可使用独立的 [`-FirmwareTaskProfile` 诊断构建](esp32/README.md#local-voice-link-and-freertos-telemetry)。

需要更新手表时，先构建，核对新生成的 `build/voice-watch.bin` 和目标 COM 口，再显式运行 `ESP-IDF: Flash Your Project`，使用串口烧录并保留 NVS。USB JTAG 调试的输出在 `ESP-IDF` 输出面板和 Debug Console。遇到 `LIBUSB_ERROR_NOT_FOUND` 时，检查设备管理器中的 USB JTAG 接口及其 WinUSB 驱动。 [VS Code 调试文档](https://docs.espressif.com/projects/vscode-esp-idf-extension/en/latest/debugproject.html) · [ESP32-S3 USB JTAG 驱动](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/api-guides/jtag-debugging/configure-builtin-jtag.html)

## 语音会话

电脑端的 `voice.assistant.provider` 决定手表上显示哪一种会话。手表的会话开关默认关闭。

- 本地使用 `provider: local`。填写 `voice.assistant.local_weights`，将 `local_server` 留空，Voice 会用内置 GGML 加载 Qwen35 GGUF。相对路径从 `voice.exe` 所在目录解析。模型加载成功后，Wi-Fi 和 BLE 都会启用手表的「本地语音会话」。
- 接入已运行的本地服务时，填写 `model` 和 `port`，将 `local_server` 与 `local_weights` 留空。服务需要在对应的 `127.0.0.1` 端口提供 `/v1/models` 和 `/v1/chat/completions`。
- 在线使用 `provider: deepseek`，默认模型为 `deepseek-flash`。电脑端 Voice 需要从其进程环境读取 `DEEPSEEK_API_KEY`。开启手表的「在线语音会话」后，转写和最近的会话文字会发给 DeepSeek。请求使用 DeepSeek 官方 HTTPS 接口。

回复在手表上显示，勾选「语音朗读」时也会播放。模型返回有效的结构化选项时，可以点选继续对话。选项与「新建会话」都在电脑确认后更新界面。

流式会话会逐步显示回复，开启朗读时可以在终稿生成前播放第一句。每轮会话只保存已经确认的终稿。

从表盘向右滑打开「最近转写」，可以浏览最多八条已完成的转写和助手回复。每条保留应用名和最多 32 KiB 的 UTF‑8 文本，并保存到手表文件分区。关闭「显示最近转写」会隐藏入口并暂停新增。

电脑端从启用归档时开始，把已完成的转写及已确认的会话存到 Voice 程序同目录下的 `history/voice.jsonl`，不会随诊断日志轮换。运行 `voice.exe --history` 可读取 UTF‑8 JSON Lines。将电脑配置里的 `voice.history.enabled` 设为 `false` 可暂停归档，已有记录仍可读取。手表和电脑的历史开关各自生效。

## Wi-Fi QUIC

1. 编辑 `voice.exe` 旁的 `config/app.yaml`。常用构建使用 `voice/build/bin/config/app.yaml`。以 `audio.source: esp32` 和 `audio.transport: quic` 启动 Wi‑Fi 语音。设置 `audio.transport: ble` 或运行 `voice.exe BLE` 可以切换到蓝牙。
2. QUIC 模式读取 `audio.quic`。`mdns_host: voice` 发布 `voice.local`，端口默认 `5443`。`certificate_thumbprint` 指向启动 Voice 的 Windows 用户个人证书库（`CurrentUser\My`）中带私钥的服务器证书。手表侧 `voice_quic.local.cmake` 使用匹配的主机名、证书身份和公开 PEM。首次设置可复制同目录的 `voice_quic.local.cmake.example`。
3. 两端使用同一把设备密钥。随机生成 32 字节，再编码为 64 个小写十六进制字符。电脑侧可填 `audio.quic.device_key`，也可将该项留空，由 `VOICE_QUIC_DEVICE_KEY` 环境变量提供。手表侧将 `VOICE_QUIC_DEVICE_KEY` 编入镜像。换钥时同步更新两端并重建、刷入手表应用。私钥保管在 Windows 证书库，设备密钥、本地配置和签名镜像留在受控存储中。
4. 电脑和手表接入同一局域网，手表时钟须在证书有效期内。手表优先解析配置的主机名，也可从 `_voice._udp.local` 服务记录读取 IPv4 地址。手表出现 `authenticated Wi-Fi voice connection ready` 即通过认证。录音后，再核对电脑日志含 `transport=wifi_quic`。活动的 BLE 语音优先。

构建默认从 `esp32/build/quic-deps` 读取 [ngtcp2 1.26.0](https://github.com/ngtcp2/ngtcp2/releases/tag/v1.26.0) 和 wolfSSL 5.9.4 的源码目录 `ngtcp2-1.26.0`、`wolfssl-5.9.4-stable`。可通过 `QUIC_NGTCP2_ROOT` 和 `WOLFSSL_ROOT` 指定其他本地路径。手表使用 `VOICE_QUIC_HOST` 和 Voice 的 DNS‑SD 服务发现电脑，UART 的 `quic_version` 记录库版本、协商的 QUIC 版本、TLS 版本和 ALPN。控制消息走可靠 QUIC 流，Opus 音频走 QUIC 数据报。换证时如公开信任证书发生变化，需同步更新手表镜像。

## 可选构建

为每种组合使用新的构建目录。下面的构建选项可单独启用。

| CMake 选项 | 功能 |
| --- | --- |
| `VOICE_DEVICE_TOOLS` | USB 屏幕镜像 |
| `VOICE_DEVICE_APPS` | 在设置中允许小应用后，通过 USB 加载 WebAssembly |
| `VOICE_WAKE_WORD` | 用上游离线模型识别「Hey Muse」，在 Sound 中手动开启 |
| `VOICE_BARGE_IN` | 实验性朗读打断。检测到插话后停止朗读，再继续说话 |
| `VOICE_LOCAL_OTA` | 从 USB 控制台发起本地 HTTPS 更新并确认新镜像 |

```powershell
idf.py -C firmware/voice/esp32 -B firmware/voice/esp32/build/mirror -DVOICE_DEVICE_TOOLS=ON build
```

USB 镜像沿用 SDK 的[镜像工具](esp32/docs/mirror.md)。小应用通过 SDK 的 USB 加载工具 `esp32/tools/voice/app.py` 运行。可选构建需要先完成该组合的内存、音频和长时间连接验证。
