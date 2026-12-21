# Xiaomi MIX Fold 3 (`babylon`) · 原生 macOS 27.3 折叠屏双系统移植

> **不是远程桌面、VNC 或模拟器。**  
> 本仓库为 **Xiaomi MIX Fold 3（代号 `babylon`，骁龙 8 Gen 2 / Qualcomm SM8550，16 GB LPDDR5X，512 GB UFS 4.0）** 提供基于 [UniXNU](https://github.com/UniXNU/UniXNU) 与 [UniXNU-sm8550-common](https://github.com/UniXNU/UniXNU-sm8550-common) 的**裸金属原生 ARM64e macOS 27.3（`macos-27.3-26C5035r`）** 完整板级支持——支持**内外折叠双 OLED 屏原生 60/120 Hz 热切与真·原彩/夜览**、**Spectra 680 四摄 + 纯内核 Virtual UVC 1.1**、**USB-C OTG 外设直连**、**小米 67W Mi-PPS 加密快充**、**Wi-Fi 7 + 原生 AirDrop**、**侧边指纹 + 触控/虚拟键盘套件**，以及**脱离电脑线的无损 HyperOS ↔ macOS 双系统**。

详细逐波次移植日志、硬件寄存器契约与踩坑速查见 [PORTING_NOTES.md](PORTING_NOTES.md)。

---

## 核心亮点

1. **折叠双 OLED 屏全链路原生体验**：内屏 `2160×1916`（DSI0）+ 外屏 `1080×2520`（DSI1）零拷贝 DPU 9.0 直扫，支持原生「系统设置 → 显示器」及控制中心 **60 / 120 Hz 双档零闪烁热切**、原生 Clamshell 合盖切屏、DPU 9.0 DSPP 硬件夜览与 Gamma-2.2 物理补偿**真·原彩显示（True Tone）**，以及 DSI 5-lane ULPS 休眠与唤醒背光竞态加固。
2. **Spectra 680 四摄 + 纯内核 Virtual UVC 1.1（SIP ON）**：裸金属驱动内/外前置 `OV20B`、后置 50MP 主摄 `IMX800`（C-PHY 3-Trio + `DW9800V` 对焦）与后置超广角 `OV13B10`；内置 **4-Slice 多线程并行 ISP（`11.6 ms/帧`）** 与**纯内核 Virtual UVC 1.1**，在开启 SIP 下由苹果原厂 `UVCAssistant` 直接接管 3 颗原生摄像头，前置镜头自动跟随开合盖切换。
3. **满血旗舰外设与生态**：Adreno 740 `NativeMetal`（同步上游最新）、`QcomIris` AV1/VP9/HEVC/H.264 硬解与 AVC/HEVC 硬编、UFS 4.0 Gear 5 2-lane（实测 **`882.5 MB/s` 写 / `1345.7 MB/s` 读**）、WCN7850 Wi-Fi 7 + 原生 AirDrop (`awdl0`) + 蓝牙、**USB-C OTG 外接键盘实机打通**、双电芯 **67W Mi-PPS 加密快充** + 80% 硬件旁路限充、侧边指纹 (`fpc1020` + QSEE) 与 48 kHz 麦克风 RNNoise 实时降噪。
4. **零写盘尝鲜 + 脱线无损双系统**：日常开发可先用 `fastboot boot` 纯内存引导零风险验证；验证通过后刷入独立双系统 `boot_a`（保留字节一致的原厂 HyperOS 内核），出门不带线即可在 **270° 纯黑 Apple Startup Manager** 选单或 macOS 桌面一键切换 `MacOS` / `HyperOS`。

---

## 硬件与系统能力适配总览表（RC9 实机已验证）

| 子系统 | 硬件芯片 / 平台 | 状态 | 实现细节与实测基线 |
| --- | --- | --- | --- |
| **CPU & 安全加密** | Qualcomm SM8550（1×X3 + 4×A715/A710 + 3×A510） | 已完备 | 8 核 SMP（SPI/Self IPI）、动态调频（`kern.unixnu_cpufreq`）、TSENS 温控、ARMv8 硬件加密、16 KiB CPU + 4 KiB GPU 混合页表；静置 CPU `8.2%–8.4%`、SoC `45–48°C` |
| **内存** | 16 GB LPDDR5X | 已完备 | macOS 可用 **`15.10 GiB`**，压缩内存上限可控（`vm_compression_limit=163840`），静置可用内存余量 `86%` |
| **GPU 图形加速** | Qualcomm Adreno 740 | 已完备 | `NativeMetal`（同步上游 `24d1597` PR #84–#88 + A740 UBWC 4.0 compute sync + `MTLHeap` 跨布局屏障 + `MTLViewport [0,1]` 深度钳位），硬件 DCVS 调频与温控 |
| **双 OLED 显示与刷新率** | 内屏 `2160×1916` (DSI0) + 外屏 `1080×2520` (DSI1) | 已完备 | DPU 9.0 零拷贝直扫（`VIG0+VIG1/CTL0` 内屏、`VIG2/CTL1` 外屏独立 `external-0`）；内外屏对称发布原生 **`60 / 120 Hz` 双档 `TimingElements`（`1000/1002`）** + `setDigitalOutMode()` WorkLoop 串行化 + `gopDirectPipeline` 节流封堵 + `CGDisplaySetDisplayMode(kCGConfigureForSession)` 零闪烁切频；原生 Clamshell 合盖切屏、DSI 5-lane ULPS、唤醒/切屏背光竞态加固，以及**纯电池合盖深睡/息屏电源键直唤外屏**（`IOPMrootDomain` + `ShengSleep`/`ButtonProbe` + `powerd` `text_fixups`） |
| **硬件夜览 & 原彩显示** | SM8550 DPU 9.0 DSPP PCC v4.0 + 3× AMS 光谱传感器 | 已完备 | 内屏 `DSPP0+1/CTL0` + 外屏 `DSPP2/CTL1`（IOMFB slot 309）+ 纯整数 65 点 Q16.16 **Gamma-2.2 OLED 补偿**；ADSP 四路光谱融合经内核 `BabylonAlsService : IOHIDEventService` 直喂 `CoreBrightness`（`babylon-truetone=1`，SIP ON 原生生效，无需守护进程） |
| **视频硬解 / 硬编** | Qualcomm Iris (`QcomIris`) | 已完备 | AV1 / VP9 / HEVC / H.264 硬件解码（`PICTURE_NOSHOW` 回收）+ AVC / HEVC 硬件编码（`4 MiB` `VtParavirt` 队列、码率/GOP/帧率/强制关键帧） |
| **摄像头 & Virtual UVC** | Spectra 680 四摄（`OV20B`×2 + `IMX800` + `OV13B10`） | 已完备 | 散聚非连续 `apps_smmu` DMA + **内核 4-Slice 并行 ISP（`11.6 ms/帧`、100% bit-exact）** + **纯内核 Virtual UVC 1.1（`stage=11`）**，在 SIP ON 下通过苹果原厂 `UVCAssistant` 暴露 3 颗原生 USB 摄像头（前置自动跟随折叠开合切换内外屏 `OV20B`、后置 50MP `IMX800` C-PHY + `DW9800V` 对焦、后置超广角 `OV13B10`），兼容 Photo Booth / FaceTime / 浏览器视频会议 |
| **双屏触控、触控板与传感器** | 内屏 ST FST2 (`0x3652`) + 外屏 ST FTM5 (`0x3640`) + ADSP SSC | 已完备 | 250 Hz 活跃轮询、四指双击触控↔触控板切换、虚拟触控板防抖、`NativeHidInput (0x9969)` 四指张开显示桌面修复、ADSP 铰链角度/霍尔/四向自动旋屏/屏下自动亮度 |
| **指纹、锁屏与交互套件** | `fpc1020` + QSEE `fpcbab.mbn` + `BabylonTouchControl` / `BabylonUnlock` | 已完备 | 侧边指纹全链路集成至锁屏与终端 `sudo`；原生 AppKit 控制中心（悬浮球/虚拟键盘/硬件监控/刷频/OTG/双系统切换）；`BabylonUnlock` 锁屏插件支持九宫格/PIN/指纹，已引入 `BabylonWindowHolder` 250 ms 强制清理彻底杜绝解锁残留黑窗 |
| **Wi-Fi 7、AirDrop 与蓝牙** | Qualcomm WCN7850 | 已完备 | Wi-Fi 7 / 802.11ax、原生 AirDrop / Handoff（`awdl0`，控制中心三态零 sudo 开关）、原生蓝牙（A2DP/HFP） |
| **音频与麦克风降噪** | 双 `CS35L41` + `WCD938x` SWRM v2.0 + `AMIC1` | 已完备 | 立体声外放、底部主麦录音、CoreAudio `ShengAudio.driver` 内嵌无锁/零分配 48 kHz Xiph RNNoise 实时降噪（`'mcdn'` 属性） |
| **USB-C OTG 外设** | DWC3 xHCI + PM8550B eUSB2 Repeater + `ArmDTPlatform` | 已完备 | 补齐 `ArmDTPlatform::PMRegisterDevice` 闭合 `IOPower` 电源树 + 10 处 `AppleUSBXHCI` Interrupter 0 补丁 + `QcomDwc3` 角色全复位与 SM8550 19.2 MHz `GFLADJ_REFCLK_LPM_SEL`；**实机验证外接 USB 键盘即插即打字**；冷启默认关闭（优先保障电脑 `en1` 连接），可通过 `kern.unixnu_babylon_otg=0\|1\|2` 或控制中心随时开关，支持 10 分钟空载自动关断与 PD 互锁 |
| **电池与 67W 快充** | 双电芯电量计 + PMIC-GLINK + 小米 Mi-PPS | 已完备 | 双电芯合并容量识别（设计 `4700 mAh`、循环/健康度/电压/电流精准上报）；**原厂及支持小米 67W 协议的第三方多协议充电头均已跑通 9 步双向 HMAC 认证**（实测 `adapter=1, fast=1, icl=6A, fcc=9.87A, AdapterDetails=67W`）；支持 `XM_PROP_SMART_CHG` 80% 硬件旁路限充与 80°C 高温自动旁路保护；1.5h+ 深睡唤醒稳定 |
| **存储与脱线双系统** | 512 GB UFS 4.0（`ShengUfs`）+ PMIC SDAM | 已完备 | UFS 4.0 Gear 5 2-lane（**`882.5 MB/s` 写 / `1345.7 MB/s` 读**，16K 对齐）+ SM8550 Rate-A HS-G4/G3 Fail-Safe PMC（防偶发回退 PWM-G1）；315 GiB macOS APFS Data + 128 GiB HyperOS 独立双分区；270° 纯黑 Apple Startup Manager、一键重启 HyperOS/Fastboot（`kern.unixnu_babylon_reboot`）、PMIC SDAM Boot Guard 与 `DarwinBoot` 每机唯一身份（`IDENTITY.BIN`） |
| **暂未适配 / 已知限制** | 基带、无线充、DP AltMode 等 | 未支持 / 说明 | 蜂窝网络（4G/5G 通话与短信）、无线充电管理、USB-C DP AltMode 外接显示器输出暂未适配；macOS 27.3 Beta 自带无 ANE 后台组件（`spotlightknowledged.updater`、`CacheDeleteExtension`）偶发无害断言，不影响日常使用 |

---

## 适配机型与前置条件

### 1. 硬件核对（务必一致）

| 项目 | 要求 | 说明 |
| --- | --- | --- |
| **机型** | Xiaomi MIX Fold 3（`babylon`） | 仅在本机完成全栈实机验证，**严禁**在其他机型上直接刷写 |
| **SoC / 规格** | Qualcomm SM8550（骁龙 8 Gen 2），**16 GB RAM + 512 GB UFS 4.0** | 当前 `board.toml` 分区参数按 512 GB 机型规划（`315 GiB` macOS Data + `128 GiB` HyperOS） |
| **Bootloader** | 已解锁 Bootloader（`unlocked: yes`） | 需先完成小米官方 BL 解锁并可进入 Fastboot |
| **宿主机环境** | Apple Silicon / Intel Mac + Xcode（含 `MacOSX.sdk`）+ Python 3 + `fastboot`（`android-platform-tools`） | 内核构建需 `env -u SDKROOT`，用户态/Payload/门禁需指定 `MacOSX.sdk` |

### 2. 动手前必须备份（零后悔防线）

1. 在 Fastboot 或 Android Root 环境下提取并妥善保存**原厂 `boot_a` 镜像**（例如 `stock-boot_a-hyperos.img`），任何时候只需 `fastboot flash boot_a stock-boot_a-hyperos.img` 即可 100% 还原原厂 HyperOS。
2. 首次给 `userdata` 调整双系统分区前，**务必备份手机内全部重要个人数据**。
3. 切勿随意删除或覆写已生成的每机唯一 `unique-chip-id`（用于保持 Apple ID / iCloud / Keychain 稳定）与 `/Library/Preferences/com.apple.windowserver.displays.plist`（保存外屏 `IOMFBUUID` 触控坐标映射）。

---

## 完整安装与部署指南

### 阶段 0：准备源码与宿主机目录

假定工作区根目录下包含以下同级仓库：

```text
<workspace>/
├── UniXNU/              # 核心构建框架与驱动子模块（含 ArmDTPlatform、GopFramebuffer、NativeMetal 等）
├── UniXNU-babylon/      # 本仓库（MIX Fold 3 板级配置、驱动、套件、测试与打包脚本）
├── uefi-sheng/          # Project SILICIUM / Mu-Silicium SM8550 UEFI 固件（建议启用 SHENG_QUIET_BOOT=1）
└── scratch/             # 本地构建缓存、原厂 boot_a 备份与打包产物（不入库）
```

同时确保已按 `UniXNU` 上游文档准备好 macOS 27.3（`macos-27.3-26C5035r`）的 `IPSW` / root 镜像缓存。

---

### 阶段 1：构建内核、打 XHCI 补丁并过全量门禁

> **关键约束**：编译内核时必须 `env -u SDKROOT`；编译完 `kernel.macho` 后**必须执行 `patch_xhci_interrupter0.py`**（USB-C OTG xHCI 必需）并跑完 `preflight_audit.py --no-cache`（包含永久 `0 SEG __NATIVE_RODATA` / `__TEXT <= 0x1db000` 门禁，避免溢出导致白苹果静默卡死）。

```bash
export MACOS_SDK=/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk
export KERNEL_MACHO="../UniXNU/out/babylon/macos-27.3-26C5035r/sheng_macos/kernel/kernel.macho"

# 1. 构建预链接内核
cd ../UniXNU
env -u SDKROOT ./unixnu kernel --device ../UniXNU-babylon --os macos-27.3-26C5035r

# 2. 应用并复验 AppleUSBXHCI 10 处 Interrupter-0 补丁（USB-C OTG 必需）
python3 ../UniXNU-babylon/scripts/patch_xhci_interrupter0.py "$KERNEL_MACHO"
python3 ../UniXNU-babylon/scripts/patch_xhci_interrupter0.py --verify "$KERNEL_MACHO"

# 3. 执行全量门禁审计：Gate A（栈/符号/0 SEG __NATIVE_RODATA）+ Gate C（16 项 ASan+UBSan 单测）+ Gate D
SDKROOT="$MACOS_SDK" python3 ../UniXNU-babylon/scripts/preflight_audit.py --no-cache
```

全部显示 `PASS` 后再进入下一阶段。

---

### 阶段 2：构建 Payload、`boot.img` 与独立双系统镜像

```bash
export MACOS_SDK=/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk
export CHIP_ID=<你的8位十六进制unique-chip-id，如 1a2b3c4d>

cd ../UniXNU

# 1. 构建 macOS Payload（unxnfat1.bin，内含 kernel.macho、gpuaddon、trustcache、unixnu.toml）
SDKROOT="$MACOS_SDK" ./unixnu payload \
  --device ../UniXNU-babylon \
  --os macos-27.3-26C5035r \
  --unique-chip-id "$CHIP_ID" \
  --uefi ../uefi-sheng

# 2. 构建标准 boot.img（可选，用于单系统或参考）
SDKROOT="$MACOS_SDK" ./unixnu bootimg \
  --device ../UniXNU-babylon \
  --os macos-27.3-26C5035r \
  --uefi ../uefi-sheng

# 3. 打包并往返校验独立双系统 ANDROID! v4 boot 镜像（原厂 HyperOS + babylon-selector + 静音 UEFI + macOS Payload）
python3 ../UniXNU-babylon/scripts/pack_dualboot_babylon.py \
  --stock-boot ../scratch/stock-boot_a-hyperos.img \
  --fd ../scratch/SILICIUM_UEFI-rc6-quiet.fd \
  --ramdisk out/babylon/macos-27.3-26C5035r/sheng_macos/payload/unxnfat1.bin \
  -o ../scratch/boot-dualboot-babylon-315g-rc8.img \
  --verify
```

确认输出满足：镜像体积 `<= 192 MiB`、拆包内核 `patch_xhci_interrupter0.py --verify` 10/10 PASS、11 根段 / `0 SEG __NATIVE_RODATA`、原厂 HyperOS 内核 SHA-256 一致。

---

### 阶段 3：首次分区初始化（0→1）与零写盘内存验证

#### A. 首次全新安装（仅第一次需要）
512 GB 机型 `userdata` 总可用约 `462.45 GiB`，本仓库默认双系统规划为：
- **前部 `128 GiB`**：保留给原厂 HyperOS（`f2fs`）；
- **尾部约 `334 GiB`**（`native-ufs-root-base=36665600`）：macOS Root 镜像 + **`315 GiB` 持久化 APFS Data 卷** + 1 GiB 日志区。

首次安装需按 `UniXNU` 标准流程将 macOS root 镜像刷入 `native-ufs-root-base` 对应 LBA，并生成初始 APFS Data 卷（详见 [PORTING_NOTES.md](PORTING_NOTES.md) 与 `UniXNU` 主仓库分区说明）。如仅升级内核/镜像，**直接跳过此步，完整保留现有全部 macOS 与 HyperOS 数据**。

#### B. 零写盘纯内存验证（每次升级强烈建议先执行）
1. 手机关机后按住 **音量下键 + 电源键** 进入 Fastboot，用 USB-C 线连接电脑。
2. 先执行纯内存引导（**不写 `boot_a`**）：
   ```bash
   fastboot devices
   fastboot boot ../scratch/boot-dualboot-babylon-315g-rc8.img
   ```
3. 屏幕出现 270° 纯黑 Apple Startup Manager 后选择 **MacOS** 进入桌面，验证显示、60/120Hz、Wi-Fi、相机、触控、指纹、OTG 与快充一切正常。

---

### 阶段 4：安装配套 macOS 套件与免密规则（可选但强烈推荐）

进入 macOS 并开启「系统设置 → 通用 → 共享 → 远程登录（SSH）」后，在宿主机编译并签名以下用户态套件（使用你本机的 Apple 签名证书），通过 `scp -O` 部署到手机：

1. **控制中心 `BabylonTouchControl.app`**（源码：`tools/BabylonTouchControl/`）：
   - 安装到 `/Applications/BabylonTouchControl.app` 并配置 `LaunchAgent`（`org.unixnu.babylon-touch-ui`）。
   - 提供悬浮球、液态玻璃虚拟键盘、触控/触控板切换、原生 60/120Hz 刷新率切换、USB-C OTG 开关、前置摄像头自动跟随开合设置、一键重启 HyperOS/Fastboot 与硬件状态监控。
   - 热更新时务必先 `sudo ditto` 替换应用包，再执行 `launchctl kickstart -k gui/501/org.unixnu.babylon-touch-ui`。
2. **自定义锁屏插件 `BabylonUnlockPlugin.bundle`**（源码：`tools/BabylonUnlock/`）：
   - 安装到 `/Library/Security/SecurityAgentPlugins/BabylonUnlockPlugin.bundle`（`chown -R root:wheel`、`chmod -R 755`）。
   - 提供侧边指纹 + 九宫格手势 + 大按钮 PIN 锁屏界面，解锁 `250 ms` 后强制清理黑窗并实时适配内外屏尺寸变化。
3. **限定作用域免密 `sudoers`**（使控制中心切换 OTG / 切屏 / 一键重启 HyperOS 零弹窗即时生效）：
   - 在手机上使用 `sudo visudo -f /etc/sudoers.d/babylon-ctl` 仅放行指定只写 `sysctl` 参数：
     ```sudoers
     %admin ALL=(root) NOPASSWD: /usr/sbin/sysctl -w kern.unixnu_babylon_otg=0, /usr/sbin/sysctl -w kern.unixnu_babylon_otg=1, /usr/sbin/sysctl -w kern.unixnu_babylon_otg=2, /usr/sbin/sysctl -w kern.unixnu_babylon_reboot=hyperos, /usr/sbin/sysctl -w kern.unixnu_babylon_reboot=macos, /usr/sbin/sysctl -w kern.unixnu_babylon_reboot=fastboot, /usr/sbin/sysctl -w kern.unixnu_babylon_display=0, /usr/sbin/sysctl -w kern.unixnu_babylon_display=1, /usr/sbin/sysctl -w kern.unixnu_babylon_display=2, /usr/sbin/sysctl -w kern.unixnu_babylon_display=3
     ```
4. **外屏触控坐标 UUID 首次对齐**（仅全新装机做一次）：
   - 如首次切换外屏后点击无响应，按 [PORTING_NOTES.md §二.7](PORTING_NOTES.md) 将 `/Library/Preferences/com.apple.windowserver.displays.plist` 中外屏 `DisplayUUIDMappings_v3` 对齐外屏 `IOMFBUUID`（先 `killall -9 cfprefsd` 再重启），之后跨重启永久生效。

---

### 阶段 5：正式刷入 `boot_a`（脱线无损双系统）与回退急救

确认阶段 3 纯内存实测全部正常后，再次进入 Fastboot 刷入 `boot_a`：

```bash
fastboot flash boot_a ../scratch/boot-dualboot-babylon-315g-rc8.img
fastboot reboot
```

- **脱线冷启**：拔掉数据线即可独立开机，默认进入 270° Apple Startup Manager 选单，按音量键/电源键（或倒计时默认）进入 **MacOS** 或原厂 **HyperOS**。
- **任意时刻一键回退原厂 HyperOS**：进入 Fastboot 执行 `fastboot flash boot_a ../scratch/stock-boot_a-hyperos.img && fastboot reboot` 即可完全恢复原厂单系统，零数据损失。

---

## 日常使用与常用 `sysctl` 速查

| 场景 | 命令 / 入口 | 说明 |
| --- | --- | --- |
| **切回 HyperOS / Fastboot** | `sudo sysctl -w kern.unixnu_babylon_reboot=hyperos`（或 `fastboot` / `macos`） | 写 PMIC SDAM 并有序重启，保留默认启动项 |
| **USB-C OTG 外设开关** | `sudo sysctl -w kern.unixnu_babylon_otg=0\|1\|2`（或控制中心） | `0` 关闭（电脑连接/充电）、`1` USB 2.0 稳定模式、`2` 实验 USB 3.x |
| **60 / 120 Hz 刷新率** | 系统设置 → 显示器 → 刷新率，或控制中心（同步 `kern.unixnu_vsync_hz`） | 原生会话级切频，零闪烁、不污染 `displays.plist` |
| **手动切内外屏** | `sudo sysctl -w kern.unixnu_babylon_display=0\|1\|2\|3` | `0` 内屏、`1` 外屏、`2` 双屏扩展、`3` 自动 |
| **查看电池与 67W 快充** | `sysctl kern.unixnu_charger_diag` | 查看双电芯容量/循环、Mi-PPS 认证（`adapter=1, fast=1`）与电荷泵电流 |
| **查看 UFS 4.0 链路** | `sysctl kern.unixnu_ufs_hw_diag` | 核验 `gear=5/5 lanes=2/2 series=1 pwrmode=0x11` |
| **查看摄像头与 UVC** | `sysctl kern.unixnu_babylon_camera kern.unixnu_babylon_uvc` | 核验四摄探测、`stage=11` 与 4-Slice ISP 帧耗时 |
| **查看原彩 / 夜览矩阵** | `sysctl kern.unixnu_dpu_pcc kern.unixnu_babylon_als_color` | 核验 DPU 9.0 PCC 矩阵与实时环境色温 CCT |
| **紧急逃生启动参数** | `babylon-uvc=0`、`ufs-hs=0`、`babylon-truetone=0`、`babylon-camera=0` | 出现兼容性异常时可在 `unixnu.toml` 中单模块关闭排查 |

---

## 仓库目录结构

| 路径 | 内容 |
| --- | --- |
| `board.toml` | 板级参数、OS 覆写、保留内存区、`dyld_shared_cache` 文本修补与 Payload 配置 |
| `PORTING_NOTES.md` | 逐波次移植记录（RC5 → RC8）、硬件寄存器契约与踩坑速查 |
| `configs/` | `sheng_macos[_4k]_defconfig` 等内核配置 |
| `dts/babylon.dts` | SM8550 内存布局、CPU、双屏及外设设备树 |
| `patches/` | `xnu-12377` 板级内核补丁序列 |
| `package/` | SM8550 DPU 9.0 + PCC 后端、Spectra 680 四摄与 4-Slice ISP（`BabylonCam*`）、纯内核 Virtual UVC 1.1（`BabylonVirtualUvc.cpp`）、ADSP 传感器与真原彩（`BabylonSensors*`、`BabylonAlsService.cpp`）、双屏触控、音频、指纹、双电芯电池与 67W Mi-PPS 认证（`ShengChargeAuth.c`、`ShengBattmgr.c`） |
| `drivers/` | 板级驱动子模块（`QcomDwc3` OTG/UCSI、`ShengUfs` Rate-A HS PMC、`QcomIris`、`Ath12kWifi`、`ShengHidInput` 等） |
| `hal/` | CoreAudio `ShengAudioPlugIn` 与内嵌 Xiph RNNoise 降噪 |
| `tools/` | `BabylonTouchControl`、`BabylonUnlock`、`BabylonCamera`、`BabylonInputMethod`、`babylon-selector`、`babylon-screen` |
| `tests/` | 16 组宿主机 ASan+UBSan 回归单测（Gate C 全量覆盖） |
| `scripts/` | `patch_xhci_interrupter0.py`、`preflight_audit.py`（含永久 `0 SEG __NATIVE_RODATA` Gate A 守卫）、`pack_dualboot_babylon.py`、`build-babylon-uvc.py` 等 |

---

## 致谢

本项目在移植与完善过程中大量参考并受益于以下开源项目与社区工作，特此致谢：

- **[GuangYiDing/OPPO-Pad-Mini-macOS-Release](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release)**：深度参考了其大量优秀的系统工程与交互设计，包括触控控制中心 / Liquid Glass 虚拟键盘 / 自定义锁屏交互体系、原生多档 `TimingElements` 刷新率热切思路、内核 4-Slice 并行 ISP 加速、OLED DSI 5-lane ULPS 真低功耗休眠与锁屏宽限、USB-C OTG 安全策略、`DarwinBoot` 每机独立身份与 PMIC SDAM Boot Guard、以及脱线双系统与文档结构。
- **[UniXNU](https://github.com/UniXNU/UniXNU)** / **[UniXNU-sm8550-common](https://github.com/UniXNU/UniXNU-sm8550-common)** / **[UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng)**：提供核心 XNU 预链接工具链、`NativeMetal`、`GopFramebuffer`、`QcomIris`、`QcomDwc3`、`ShengUfs`、`Ath12kWifi` 以及纯内核 Virtual UVC 1.1 等关键上游底座。
- **[lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)** 与 **[mccding/Snapdragon8Elite-Hackintosh](https://github.com/mccding/Snapdragon8Elite-Hackintosh)**：提供骁龙平台 macOS 移植、沙盒兼容与外设调试思路参考。
- **[ianchb/xiaomi-mipps-auth](https://github.com/ianchb/xiaomi-mipps-auth)** 与 **Project SILICIUM / Mu-Silicium**：提供小米 Mi-PPS 快充认证协议参考与 SM8550 UEFI 引导固件底座。

---

## 风险说明与免责声明

- 本项目属于高度实验性的裸金属底层系统移植工程，涉及 Bootloader 解锁、UFS 分区规划与 `boot_a` 刷写，存在数据丢失或需重新线刷救砖的风险。
- **强烈建议先通过 `fastboot boot` 零写盘内存测试全部核心功能，并永远保留原厂 `stock-boot_a-hyperos.img` 备份后再刷写 `boot_a`。**
- 本项目仅供个人学习与技术研究使用，使用过程中需自行遵守 Apple 软件许可与当地法律法规；任何硬件损坏或数据损失由操作者自行承担。
