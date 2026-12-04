# OpenHDA-ALC257


由于OpenHDA-Universal的自动配置超过预期，不再设置单独的适配项目。通用自动扫描OpenHDA项目在[OpenHDA-Universal](https://www.google.com/search?q=https://github.com/angus666888/OpenHDA-Universal)。ALC257使用通用方案。




面向 **Lenovo Y7000p-2020h（Realtek ALC257）** 与 **macOS 26（x86_64）** 的纯 `IOAudioFamily` 单 kext HD Audio 驱动：零外部 kext 依赖、零系统分区修改、保留 SIP 与 `AppleUSBAudio`，直接通过 OpenCore EFI 注入即可工作。



> 如果你使用的是其他型号的标准 HDA 声卡，欢迎查看通用适配版本（含 AI Agent 辅助提示词与实机对照范本）：[OpenHDA-Universal](https://www.google.com/search?q=https://github.com/angus666888/OpenHDA-Universal)。

---

## 核心优势

1. **零静态依赖、零 Root Patch、保留 SIP 与 USB 音频**
   - 不依赖 Lilu / AppleALC，不修改 `/System/Library/Extensions`，无需关闭 SIP。
   - `Info.plist` 仅链接 `IOPCIFamily` 与基础 KPI，通过 `IOAudioBridge` 在运行时延迟动态绑定 `SystemKernelExtensions.kc` 中的系统 `IOAudioFamily 740.1`，彻底避开 `BootKernelExtensions.kc` 链接冲突，不影响 `AppleUSBAudio` 与外置 USB/雷电声卡。
2. **4 路独立音频引擎 + 真·同时双输出 / 双输入 + 原生热插拔**
   - `Internal Speakers`、`External Headphones`、`Internal Microphone`、`External Microphone` 各自拥有独立的 `IOAudioEngine` 与独立 HDA DMA Stream，支持同时双路输出与双路录音。
   - 复刻原生 `AppleHDA` 的 `'jack'` (`0x6A61636B`) `IOAudioToggleControl` 热插拔事件：耳机与外置麦仅在插入时动态挂载，拔出即彻底卸载，不残留 `0/0` 僵尸设备。
   - 内置 Realtek `Node 0x20` COEF 自动检测，插入 3.5mm 二合一接口时自动区分 3 段 TRS（纯耳机）与 4 段 TRRS（CTIA/OMTP 耳麦）并切换偏置供电。
3. **深度对齐 `AppleHDA` 的音频引擎层**
   - `MXCSR` 浮点防非规格化保护（`0x9FC0`）+ `sfence` DMA 写屏障。
   - `clipOutputSamples()` 消费完即清零 `mixBuf` 对应区间，彻底根治无 erase head 导致的 1–1.5 秒周期性饱和爆音。
   - 感知 Intel HDA 输出 FIFO 预取的回绕时间戳校正（`curFrame <= N/2` 保护），避免中断略早于 `LPIB` 归零时的时间戳倒退。
   - 输入端内置 80 Hz 一阶直流/低频高通滤波，显著压低笔记本内置麦克风底噪。

---

## 已验证硬件与 4 路通路

- **验证机型**：Lenovo Legion Y7000p-2020h
- **HDA 控制器**：Intel HDAS (`8086:06c8`)
- **声卡芯片**：Realtek ALC257（Vendor `0x10EC0257`，Subsystem `0x17AA3875`）
- **运行环境**：macOS 26.7.1（25G241，x86_64；Xcode / MacOSX26.5.sdk 编译）

| 音频端点 | HDA 硬件通路 | DMA Stream / Tag | 关键参数 |
|---|---|---|---|
| **Internal Speakers** | `DAC 0x02` → `Pin 0x14` (`connIndex=0`) | `sd=7`, `tag=1` | `pinCtl=0x40`, `EAPD=true` |
| **External Headphones** | `DAC 0x03` → `Pin 0x21` (`connIndex=1`) | `sd=8`, `tag=3` | `pinCtl=0xC0`, `EAPD=true`, `unsolTag=0x01` |
| **Internal Microphone** | `Pin 0x12` → `Selector 0x24[0]` → `ADC 0x07[0]` | `sd=0`, `tag=2` | `pinCtl=0x20`, 80 Hz 高通去底噪 |
| **External Microphone** | `Pin 0x19` → `Mixer 0x23[1]` → `ADC 0x08[0]` | `sd=1`, `tag=4` | `pinCtl=0x24` (`VREF_80`), `Node 0x20` ComboJack COEF |

---

## 代码架构

| 模块 | 职责 |
|---|---|
| `OpenHDA/HDARegs.hpp` | 纯 Intel HDA Rev 1.0a 寄存器偏移、Verb 与 16-bit Stream Format 编码器（零 IOKit 依赖） |
| `OpenHDA/HDAOpenTransport.{hpp,cpp}` | PCI BAR0 MMIO、Intel TC0 / No-Snoop 修复、CORB/RIRB 动词总线、BDL-DMA 零拷贝环、MSI/INTx 中断 |
| `OpenHDA/HDACore.{hpp,cpp}` | 静态配置查表（`Generated/CodecProfiles.inc`）+ 通用 `Pin Default (0xF1C)` 自动路由 + Realtek `Node 0x20` COEF 耳麦检测 |
| `OpenHDA/IOAudioBridge.{hpp,cpp}` | 零静态链接动态绑定 `IOAudioFamily 740.1` 的虚表桥接层 |
| `OpenHDA/OpenHDAEngine.{hpp,cpp}` | 独立端点 `IOAudioEngine`：16/24-bit、44.1–192 kHz 动态切换、软硬件音量/静音、`clipOutputSamples` / `convertInputSamples` |
| `OpenHDA/OpenHDADevice.{hpp,cpp}` | PCI Class `0x0403` 匹配、D0/D3 电源管理、热插拔动态引擎启停与 IORegistry 诊断属性发布 |
| `Tools/codec2kext.py` | 一键将 Linux ALSA `codec#0`（`.txt` / 无后缀 / `.docx` / `.rtf`）或 JSON 转换为 `OpenHDA/Generated/CodecProfiles.inc` |

---

## 编译与安装（OpenCore EFI 注入）

1. 用 Xcode 打开 `OpenHDA.xcodeproj`，选择 `OpenHDA` target（`ARCHS=x86_64`，关闭 C++ Exceptions & RTTI）编译生成 `OpenHDA.kext`。
2. 将 `OpenHDA.kext` 放入 `EFI/OC/Kexts`，并在 `config.plist -> Kernel -> Add` 中启用（请同时禁用 `AppleALC` / `VoodooHDA` 避免设备抢占）。
3. **不要**安装到 `/System/Library/Extensions` 或 `/Library/Extensions`。

### 只读诊断验证命令

重启进入系统后，可运行以下只读命令检查驱动加载状态、耳麦检测与各引擎运行计数：

```zsh
kextstat | grep -i openhda
ioreg -c IOAudioDevice -l | grep -E "OpenHDADiagJack|OpenHDADiagMic"
ioreg -r -c IOAudioEngine -l | grep -E "IOAudioEngineDescription|IOAudioEngineState|OpenHDADiag"
```

---

## 自定义与启动参数

### 重新生成 Codec 配置

```bash
python3 Tools/codec2kext.py your_codec_dump.txt --export-json Tools/profiles --merge
```

如需为特殊机型补充厂商私有初始化指令（如 COEF / GPIO），在导出的 `Tools/profiles/*.json` 的 `"initVerbs"` 中追加 `{ "nid": ..., "verb": ..., "param": ... }` 后重新运行脚本并编译即可。

### Boot-Args（免重编译调试）

- `openhda_debug=1`：输出详细 `IOLog` 动词、路由与采样率切换日志
- `openhda_generic=1`：跳过内置静态表，强制走通用 Pin Default 自动路由
- `openhda_noinput=1`：禁用录音引擎（仅测试播放通路时使用）

---

## 已知边界

- **系统版本 ABI**：`IOAudioBridge.hpp` 中的虚表槽位当前对齐 **macOS 26.7.1（`IOAudioFamily 740.1`）**；若后续 macOS 大版本改动 `IOAudioFamily` 虚表布局，需重新核对槽位偏移。
- **数字音频**：目前专注于模拟扬声器 / 耳机 / 内外置麦克风，尚未实现 HDMI / DisplayPort 音频与 ELD 解析。
- **非 HDA 总线**：不适用于 Intel SST/SOF（I2S / SoundWire / DMIC）或 AMD ACP PDM 等非 HDA 1.0 总线音频设备。
