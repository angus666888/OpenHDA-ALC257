# OpenHDA.kext

Pure `IOAudioFamily` single-kext HD Audio driver for macOS 26 (x86_64), zero external kext dependencies (no Lilu/AppleALC, no root patch, OpenCore EFI injection only).

## Architecture (4 Minimal Layers)

| File | Responsibility |
|---|---|
| `OpenHDA/HDARegs.hpp` | Pure Intel HDA Rev 1.0a register offsets, verbs, and format encoders (zero IOKit dependency). |
| `OpenHDA/HDAOpenTransport.{hpp,cpp}` | PCI BAR0 MMIO, Intel TC0 snoop fix, CORB/RIRB verb bus, 4-entry BDL-DMA zero-copy ring, MSI/INTx IRQ. |
| `OpenHDA/HDACore.{hpp,cpp}` | Portable zero-STL codec engine: exact built-in profile lookup (`Generated/CodecProfiles.inc`) + universal HDA Pin Default (`0xF1C`) auto-routing fallback. |
| `OpenHDA/OpenHDAEngine.{hpp,cpp}` | `IOAudioEngine` subclass: 16-bit & 24-bit (32-bit MSB-aligned container), 44.1–192 kHz dynamic format switching, hardware volume/mute, `getCurrentSampleFrame` (`SDnLPIB`), `clipOutputSamples` / `convertInputSamples`. |
| `OpenHDA/OpenHDADevice.{hpp,cpp}` | `IOAudioDevice` subclass: PCI Class `0x0403` matching, D0/D3 power management, Unsolicited Jack Sense hot-plug routing. |

## Geek Customization Guide

### 1. Add Your Own Codec in 1 Command
Dump your codec under Linux (`cat /proc/asound/card0/codec#0 > my_codec.txt`) or use a `.docx`/`.json` file, then regenerate `CodecProfiles.inc`:

```bash
python3 Tools/codec2kext.py my_codec.txt \
  --export-json Tools/profiles \
  -o OpenHDA/Generated/CodecProfiles.inc
```

To combine multiple codecs into one kext, pass all dump/JSON files together:

```bash
python3 Tools/codec2kext.py Tools/profiles/*.json -o OpenHDA/Generated/CodecProfiles.inc
```

### 2. Custom Vendor Quirks / COEF Verbs
Open your exported JSON in `Tools/profiles/` and append entries to `"initVerbs"` (supports both 4-bit verbs like `0x4`/`0x5` COEF writes and 12-bit verbs):

```json
"initVerbs": [
  { "nid": 32, "verb": 4, "param": 16 },
  { "nid": 32, "verb": 5, "param": 0 }
]
```

Re-run `codec2kext.py` and rebuild in Xcode.

### 3. Runtime Boot-Args (No Recompile Needed)
- `openhda_debug=1` — verbose `IOLog` tracing for verbs, routing, and format switches
- `openhda_generic=1` — bypass built-in profiles and force the universal Pin Default auto-router
- `openhda_noinput=1` — disable capture/mic stream (playback-only bring-up)

## Build Notes (macOS 26.5 SDK -> macOS 26.7.1 Runtime)
- Open `OpenHDA.xcodeproj` in Xcode and build target `OpenHDA` (`ARCHS=x86_64`, `-fapple-kext -Wno-#warnings`, C++ exceptions & RTTI disabled).
- `Info.plist` links `com.apple.iokit.IOAudioFamily = 1.0` and KPI baseline `bsd 8.0 / iokit 9.0.0 / libkern 9.0.0 / mach 9.0.0`.
- Inject the built `OpenHDA.kext` via OpenCore `EFI/OC/Kexts` (`Kernel -> Add`). Do not install to `/System/Library/Extensions`.
