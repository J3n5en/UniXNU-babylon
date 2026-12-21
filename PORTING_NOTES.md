# Xiaomi MIX Fold 3 (`babylon`) macOS 27.3 移植记录与踩坑指南

硬件平台：Xiaomi MIX Fold 3（`babylon`，Qualcomm SM8550，16 GB RAM，512 GB UFS）  
目标系统：macOS 27.3 (`macos-27.3-26C5035r`，16 KiB CPU / 4 KiB GPU 混合页表 + NativeMetal)  
启动方式：独立双系统 `boot_a`（RC8，SHA-256 `a9adfd3c...`）：270° 纯黑 Apple Startup Manager（`MacOS` 315 GiB APFS + 原厂字节一致 `HyperOS` 128 GiB），脱离电脑冷启动；日常开发调试优先使用 `fastboot boot` 临时内存引导验证。

---

## 一、已实机验证可用功能（RC5 `boot_a` 全功能实测通过）

- **双系统与纯黑启动**：270° 纯黑 Apple Startup Manager（`MacOS` / `HyperOS` 双图标 + 居中正立白苹果，零角落彩块、零 Silicium 刷屏日志），纯 SPMI `SDAM 0x7149/0x7148` 标志切系统并在进 `MacOS` 前自动清除残留 Fastboot 标记（从 macOS 重启回到双系统选单）。
- **核心系统**：15.10 GiB 可用内存、315 GiB APFS Data 分区、NativeMetal (Adreno 740)、1.5h+ 深睡唤醒稳定。
- **双屏独立原生显示（120 Hz 零拷贝直扫）**：
  - 内屏：`UniXNU Display`，`2160×1916`（HiDPI `1080×958 @ 2x`，DSI0，`VIG0+VIG1/CTL0`）
  - 外屏：`MIX Fold 3 Outer`，`1080×2520`（HiDPI `540×1260 @ 2x`，DSI1，`VIG2/CTL1`，独立 `external-0` 热插拔）
  - 运行时 `60/120 Hz` 切换（`kern.unixnu_vsync_hz`）、原生 Clamshell 合盖切屏（`kern.unixnu_babylon_clamshell`）、`sysctl kern.unixnu_babylon_display=0|1|2|3`
- **双屏硬件夜览 & 内核原生真·原彩显示（True Tone）**：
  - SM8550 DPU 9.0 DSPP PCC v4.0 硬件色温矩阵（内屏 `DSPP0+1/CTL0`、外屏 `DSPP2/CTL1`，`kern.unixnu_dpu_pcc`）；
  - ADSP 四路光谱融合 `dual_cct` / `cct_front` / `cct_front_sec` / `cct_back` → 内核 `BabylonAlsService (IOHIDEventService)` 直喂 macOS `CoreBrightness`（`babylon-truetone=1`，SIP 开启原生生效，`kern.unixnu_babylon_als_color`）。
- **内外双屏独立触控 & 传感器**：
  - 内屏 ST FST2 (`0x3652`) + 外屏 ST FTM5 (`0x3640`)，250 Hz 活跃轮询、四指双击触控↔触控板切换；
  - ADSP 铰链开合检测、四向自动旋屏、屏下 ALS 自动亮度（OLED 自发光扣减 + 迟滞防抖）。
- **Spectra 680 四摄 + 1080p 软件 ISP（`babylon-camera=3`）**：
  - 四颗传感器实机探测通过：内屏前置 `OV20B (0x2042)`、外屏前置 `OV20B (0x2042)`、后置超广角 `OV13B10 (0x0d42)`、后置主摄 `IMX800 (0x0800)`；
  - 前置内外屏 + 后置超广角实机 L3 采流（散聚非连续 `apps_smmu` DMA + 全分辨率 3×3 双线性 Bayer 解马赛克 + UV 色度降噪 + Y 保边降噪锐化 + 原子 Group Hold AE/AWB），`CMIOExtension 1.0 (2)` 在 SIP 开启下经静态 TrustCache 放行，菜单栏支持前置 **`自动` / `内屏` / `外屏`** 开合盖热切换。
- **音频与麦克风降噪**：双 `CS35L41` 扬声器 + 底部主麦 `AMIC1` + `ShengAudio.driver` 零分配/零锁 48 kHz Xiph RNNoise 实时降噪（CoreAudio `'mcdn'` 属性）。
- **连接、电源与安全**：Wi-Fi 7 (`WCN7850`) + AirDrop/Handoff (`awdl0`) + 蓝牙、双电芯电池 + USB-PD / MiPPS 快充与 80% 硬件旁路限充、侧边指纹 (`fpc1020` + QSEE `fpcbab.mbn`) 全链路集成至 `BabylonTouchControl` / 九宫格锁屏 / 系统管理员授权弹窗。

---

## 二、关键踩坑与根因速查

### 1. 外屏帧缓冲映射导致 `pmap_enter_pv: unexpected PV head` 内核崩溃
- **现象**：映射 ABL 保留的外屏帧缓冲 `0xb8fc9900`（`1080×2520×4`）时直接 panic，或外屏出现 XNU 内存花屏。
- **根因**：`DarwinBoot` 把 `cont_splash_region` 尾部回收进了 `darwinboot-memory-outside`，XNU 将 `0xb8fc9900..0xb9a2b600` 当普通 RAM 纳管并建了 PV 表。
- **解法**：在 `board.toml` 的 `owned_memory_outside_reserved` 中显式预留 `"0xb8fc8000:0xa68000"`（16K 对齐）。

### 2. Write-Combine (`kIOMapWriteCombineCache`) 显存严禁 `memset`/`bzero`
- **现象**：对外屏 WC 映射缓冲区调用 `memset`/`bzero` 会触发数据中止。
- **根因**：ARM64 的 `memset`/`bzero` 对大块内存会发射 `dc zva`，在 `MT_NORMAL_NC` 属性内存上非法。
- **解法**：清屏统一改用显式 `volatile uint32_t` 逐像素写循环 + `dsb sy`。

### 3. `NativeLegacyDisplay` 成员初始化规则与 `init()` 遗漏
- **坑 A（成员默认值）**：`NativeLegacyDisplay` 新增成员变量**不能**写类内默认初始化器（`= nullptr`/`= false`），否则编译器生成构造期 `memset`，触发 `build-gop-legacy-display-27.py` 的 C2 构造函数绑定审计失败（IOKit 分配的对象本身已清零）。
- **坑 B（漏调 `init()`）**：在 `LegacyDisplayProbe.cpp` 分配第二个 `NativeLegacyDisplay` 实例 `outerDisp` 时漏掉 `outerDisp->init()`，会导致 `attach`/`start` 踩空 `fRegistryTable` 直接开机重启。
- **坑 C（全局单实例回调抢占）**：副屏实例（`isOuterInstance == true`）必须跳过 `startDirect()`、`sheng_dpu_vblank_register()`、`native_adreno_register_display_wake()` 及 `native_legacy_panel_off` / `sheng_display_standby_notify()`，防止抢占内屏回调。

### 4. 单显示器热插拔改分辨率被 WindowServer 忽略
- **现象**：尝试在单一主屏（`isMainDisplay() == true`）上用 `hotPlug_notify` 或多 `TimingElement` 切换 `2160×1916 ↔ 1080×2520`，WindowServer 完全忽略，且 CoreDisplay 会过滤 `ActiveHeight > NativeFormatVerticalPixels` 的模式。
- **解法**：注册第二个独立 `NativeLegacyDisplay` 实例（`isMainDisplay() == false`），由 macOS 原生多显示器框架管理热插拔。

### 5. 双 `NativeLegacyDisplay` 缺 `"external" = Yes` 导致外屏覆盖内屏
- **现象**：启动后 `IOMobileFramebuffer` 枚举到 `FB Count = 2`，但 WindowServer 只打开了第二块（外屏），内屏留在开机日志。
- **根因**：`IOMobileFramebuffer.framework` 的 `iomfb_match_callback` 调用 `isServicingExternal()` 检查 `IOService` 平面属性 `"external"`；缺失时两块屏都被命名成 `"LCD"`，后者直接覆盖前者。
- **解法**：给外屏实例在 `registerService()` 前设置 `setProperty("external", kOSBooleanTrue)`，内屏保留 `"LCD"`，外屏自动成为 `"external-0"`。

### 6. 外接屏触发 10-bit `'b3a8'` (`MTLPixelFormat 550`) 导致 `WindowServer` 崩溃
- **现象**：外屏热插拔瞬间 `WindowServer` 反复崩溃在 `WSCompositeDestinationCreateWithMetalTexture`，`NativeAdrenoMetal` 报错 `mtlFmt=550 nmFmt=0 1080x2520`。
- **根因**：`QuartzCore` 的 `IOMFBDisplay::framebuffer_pixel_format()` 对外部显示器走了 `b3a8`（10-bit XR，对应 `MTLPixelFormatBGR10_XR = 550`），而 Adreno 740 `NativeAdrenoMetal` 不支持该格式。
- **解法**：在 `board.toml` 的 `text_fixups` 增加两条 `dyld_shared_cache_arm64e.03` 修补（`+0x5de116c` 与 `+0x5de117c`），让外屏与内屏一样强制使用 8-bit `BGRA`（`mtlFmt=80`）。

### 7. 外屏触控坐标命中测试落空（持久化 Display UUID 不匹配）
- **现象**：外屏 SPI 与 HID 均正常上报，WindowServer 也收到 `contact touching/none`，但 `touchstats` 中 `destinations` 为空、点击无响应。
- **根因**：
  1. `SkyLight` 的 `WSGetDisplayBoundsForUUID()` 按 `CGDisplayCreateUUIDFromDisplayID()` 匹配屏幕；内置屏的 `CGDisplayUUID` 直接等于 `IOMFBUUID`，但**外部显示器**首次接入时会被 `WindowServer` 分配一个随机 v3 持久化 UUID 存进 `/Library/Preferences/com.apple.windowserver.displays.plist`（`DisplayUUIDMappings_v3`），与外屏触控上报的 `displayUUID` (`IOMFBUUID`) 不一致。
  2. 修改 `/Library/Preferences/com.apple.windowserver.displays.plist` 时，**必须先 `killall -9 cfprefsd` 再重启 `WindowServer`**，否则 `cfprefsd` 会把内存缓存里的旧 UUID 写回覆盖。
- **解法**：把 `com.apple.windowserver.displays.plist` 中外屏条目映射的 UUID 改为外屏的 `IOMFBUUID`（本机为 `148E2CDD-DD69-5917-A192-3B9CFC4542F1`），随后刷新 `cfprefsd` 并重启 `WindowServer`（或重启系统）。持久化后跨重启永久生效。

### 8. 外屏触控芯片 `0x3640` 为 ST FTM5（非内屏 FST2 `0x3652`）
- **现象**：沿用内屏 FST2 协议读取外屏返回 `fw=0000 ev=0`。
- **根因**：`0x3640` 是 ST FTM5 (`fts_521`)，SPI FIFO 读命令为 `0x87` + 1 dummy byte + 8 字节事件，开启扫描需发送 `{0xA0, 0x00, 0x01}`，开中断为 `{0xA4, 0x01, 0x01}`，坐标为 16-bit 超分 `10800×25200`。
- **解法**：在 `package/TouchProbe.cpp` 按 `chipId == 0x3640u` 自动分流 FTM5 协议路径。

### 9. 内置麦克风无声
- **根因（三连坑）**：
  1. `babylon` 主麦是底部 `AMIC1`（`ADC1` / `MICB1 0x3022`），不是 `sheng` 的 `AMIC3`（`ADC2`）。
  2. 供电缺少 `bobb1`（`pm_humu_bob1`，3300 mV）投票。
  3. SM8550 SWRM v2.0 Master Port 1 基址是 `0x1224`（非 `0x1124`），且需配置 `SWR_MIC0` (`tx+0x100 = 1`)。
- **解法**：均已在 `package/AudioProbe.cpp` 修复。

### 10. 折叠合盖自动检测现状
- 实测全芯片 210 个 AP TLMM GPIO（含 DTS 中的 `hall_key` GPIO 17）在物理合盖/开盖时均无电平变化；折叠角度传感器由 ADSP/SSC（`0x190` `SNS_CLIENT_SVC`）接管，且依赖 Android `/vendor/etc/sensors/config` 注册表。
- 因此目前通过 `tools/babylon-screen.c` + `/etc/sudoers.d/babylon-display` + 桌面快捷方式实现免密一键切换内外屏/双屏。

### 11. 双系统磁盘容量（为何 macOS 仅 ~100 GB）
- 512 GB 机型 `userdata` 实测 `462.45 GiB`（LBA `3094592..124322810`）。当前为保留 Android 双系统，前 `340 GiB` 留给 Android `f2fs`，`root_lba = 92224000` 起的尾部 `122.45 GiB` 划给 macOS（`16.4 GiB root + ~9 GiB 间隙 + 96 GiB Data (103.1 GB) + 1 GiB 日志`）。
- 由于 `ShengUfs` 是从分区末尾倒推计算 Data 起始 LBA（`last + 1 - 1GiB - data_gib`），无法直接在线拉大 APFS 容器；如需扩容（继续双系统扩至 200~300 GiB，或纯 macOS 单系统用满 ~440 GiB），需先备份 macOS 数据、调整 Android 分区与 `root_lba`/`data_gib` 后重刷 root 并重新初始化 Data。

---

## 三、常用构建与部署命令

### 1. 构建内核 + Payload + `boot.img`
```bash
cd <workspace>/UniXNU && \
env -u SDKROOT ./unixnu kernel -D ../UniXNU-babylon --os macos-27.3-26C5035r && \
SDKROOT=/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk ./unixnu payload -D ../UniXNU-babylon --os macos-27.3-26C5035r --unique-chip-id <unique-chip-id> --uefi ../uefi-sheng && \
SDKROOT=/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk ./unixnu bootimg -D ../UniXNU-babylon --os macos-27.3-26C5035r --uefi ../uefi-sheng
```

### 2. Fastboot 临时引导
```bash
fastboot boot <workspace>/UniXNU/out/babylon/macos-27.3-26C5035r/sheng_macos/boot/boot.img
```

### 3. 编译外屏切换工具 `babylon-screen`
```bash
SDKROOT=/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk \
xcrun clang -O2 -arch arm64 tools/babylon-screen.c \
  -framework CoreGraphics -framework ColorSync -framework CoreFoundation \
  -o babylon-screen
```

---

## 四、UX 对齐、GPU 稳定性修复与运维里程碑（实机已验收）

### 1. Wave 2A 内核与驱动增强
- **无刘海 ADT & 真机标识**：`board.toml` 覆写 `artwork-device-subtype=0`、`partially-occluded-display=0`、`has-round-cornered-mac-display=0`、`builtin-battery=1` 等属性，严格保留根 `model="Mac17,11"` 与 `chip_id="6050"` 保真 Apple 服务。
- **AirDrop / AWDL & ARM 硬件加密**：`BootWatchdogPolicy.c` 内置 `awdl=1`（WCN7850 AirDrop 实机收发文件通过）；新增 `babylon-arm-crypto-isar0.patch` 动态探测 `ID_AA64ISAR0_EL1` 启用用户态 `AES/PMULL/SHA1/SHA256`。
- **内核态 `/Library/Apple` 物化**：新增 `babylon-materialize-library-apple.patch`，在早期启动 `native_owner_macos_data_prepare()` 幂等物化 `Extensions/LaunchAgents/LaunchDaemons/Receipts/InstallerSandboxes`，规避 SIP + 只读模板软链导致的 `.pkg` 写入 `EROFS`。
- **触控 / HID & 安全保底**：`ShengHidInput` 集成 1-Euro 滤波、4 指双击触控↔触控板热切（11 项手势）、Vendor Control HID Report 6/7（`0x27c6:0x9968/9969` 零 TCC 键盘注入）并完整保留内外双屏独立 `displayUUID`；`ButtonProbe.cpp` 支持动态音量键；`ThermalProbe.cpp` 增加 120°C 过温安全关机保底。
- **登录项（BTM）清理**：`build-boot-runtime.py`、`build-wifi-userspace.py`、`org.unixnu.sheng-fingerprint.plist`、`music-bridge/build.py`、`make-gpu-addon.py` 全部持久化 `AssociatedBundleIdentifiers = ["org.unixnu.BabylonTouchControl"]`，登录项「允许在后台」零 `Unknown Developer` 杂项。

### 2. Tier 1 用户态 UX 套件（`tools/`，Developer ID 签名）
- **`BabylonTouchControl.app`**（`tools/BabylonTouchControl/`）：液态玻璃虚拟键盘（`70%~130%` 尺寸实时缩放、Docked/Floating/Split 全模式自由拖动移位与双击归位）、首页/弹窗三档功耗模式（`kern.unixnu_power_mode`）+ 实时温控/三丛集频率监控、80% 护电池限充（`kern.unixnu_charge_limit`）、苹果菜单锁屏 / `Ctrl+Cmd+Q` 无缝跳转九宫格锁屏。
- **`BabylonUnlock`**（`tools/BabylonUnlock/`）：3×3 九宫格手势 + PIN 液态玻璃锁屏（PBKDF2-150k + AES-256-GCM 绑定 `IOPlatformUUID`），彻底剔除 `displays.plist` 写入逻辑以保护外屏触控 `DisplayUUIDMappings_v3`，内置 1 秒回滚脚本 `restore_authdb.sh`。
- **`OPDInputMethod.app`**（`tools/BabylonInputMethod/`）：自包含 `librime 1.18` + 雾凇拼音（`rime-ice`），通过本地 UNIX DGRAM 与虚拟键盘顶部候选栏零延迟联动。

### 3. NativeAdrenoMetal（Adreno 740）三大实机驱动修复（`UniXNU/drivers/NativeMetal`）
1. **Chrome 159 / EnsoCode `dawn_entry_point` GPU 三连崩**：修复 `cpp/air-to-nir/src/ir3_pipeline.cpp` `loop_iv_strength_reduce()` 在 preheader 跨块引用循环内 `load_const` 破坏 SSA dominance 的缺陷，实测 `--gpu-recent-crash-count=0` 满血硬解。
2. **Weather.app 启动闪退**：在 `NativeAdrenoMetalV2` + `pm4-a740` 补齐 `DEPTH_MIPMAPPED`（`D16/D32F/S8/D32F_S8`）`TILE6_3` mip 金字塔与子视图支持。
3. **Weather.app 卡片毛玻璃双类花屏**：
   - 修复 A740 UBWC 4.0 Compute 缓存一致性（默认关闭不安全 `allow_a740_ubwc_uche`、`SetComputeBindless` 补齐 `ensure_ubwc_flag_init`、`metal-plan` 在 `MTLHeap` `UBWC_4 ↔ TILE6_3` 跨布局别名同步中传递 `involves_ubwc`、`<=512×512` CS 纹理走 `TILE6_3`）；
   - 修复 A740 FP16 FTZ 导致 `droplets_fragment` `0/0 → +inf` 浮雕方块（新增 `promote_f16_rcp_denorm_cone_to_f32`，AIR 缓存升至 `air-to-nir-v116-tpcap` 自动失效旧缓存），实机零花屏。

### 4. Wave 2B 传感器预研 & Tier 3 运维脚本
- **Wave 2B 预研（待接线）**：新增 `scripts/pack_sensors_registry.py`、`package/BabylonSensorsProto.h`、`package/BabylonSensors.cpp` 与 `tests/babylon_orient_host_test.cpp`（ASan/UBSan 7/7 套件通过），准备通过 `SmmuBypass.h` + FastRPC 反向隧道打通 QMI `0x190` 折叠角度与自动旋屏。
- **Tier 3 运维工具**：新增 `scripts/build_and_audit.sh`（一键三阶段 `SDKROOT` 构建+门禁）、`scripts/preflight_audit.py`（Gate A 栈帧/符号 + Gate C 并行缓存 ASan/UBSan 单测 + Gate D `boot.img`/`uefi-chunks`/`args < 1000 B`/UUID 校验）、`scripts/boot_macos.sh`、`scripts/check_prereqs.sh`、`scripts/grow_data_seed.py`。

### 5. 实机已验证避坑速查
- **`siriknowledged` + `TV.app` 地区重注册死循环**：若后台 CPU 异常飙高并伴随地区重注册日志，执行 `killall -9 siriknowledged` 即可解除。
- **无定位源时区偏移**：手动锁定 `sudo systemsetup -settimezone Asia/Shanghai`（避免自动时区无 GPS/CoreLocation 漂移）。
- **非 SEP 账号 Gatekeeper「仍要打开」密码报错**：直接对第三方应用执行 `xattr -dr com.apple.quarantine /Applications/<App>.app` 放行。
- **SSH 冷启自启**：通过 Developer ID 签名的 `babylon-exec` 包装 `/Library/LaunchDaemons/com.babylon.sshd-autostart.plist`（归属 `org.unixnu.BabylonTouchControl`），确保跨重启 SSH 稳定在线且不污染登录项。
- **CommandLineTools 同步**：因 `26C5035r` 不在公共 Software Update 目录，从宿主机同步 `/Library/Developer/CommandLineTools` 与 `/var/db/receipts/com.apple.pkg.CLTools_*.{bom,plist}` 并执行 `sudo xcode-select -s /Library/Developer/CommandLineTools`，即可直接安装与运行 Homebrew。

---

## 五、Wave 2B：ADSP 传感器全家桶、60/120Hz 省电切换与原生 Clamshell 合盖（实机已验收）

### 1. 内核与驱动核心能力
- **ADSP / SSC 传感器链路全通（`babylon-sns=1`）**：
  - `QcomQrtr.{h,c}` + `ShengQrtr.c` 修复 `RESUME_TX`（载荷 `{local_node, dst_port}`，包头回指对端），`MAX_PACKET` / `IPCRTR intent_size` 提至 `4096`，导出纯客户端端口绑定 `sheng_qrtr_bind_port()` / `sheng_qrtr_send_data()` / `sheng_qrtr_find_service()`。
  - `board.toml` 将 ADSP 预留区 `0xd0000000:0x11000` 扩至 `0xd0000000:0x30000`；`AdspProbe.cpp` 客户端数 `4 → 6` 并按需拉起 `babylon_sensors_start()`；`pack_sensors_registry.py` 打包 `OPDSNSR1` 传感器注册表供 FastRPC 反向隧道安全按路径伺服。
  - `BabylonSensors.{h,cpp}` 实现 QMI `0x190` 折叠铰链（`hinge_angle`）、加速度计四向自动旋屏（纯整数、`rotOffset=1u` 适配 MIX Fold 3 内屏原生方向）、屏下光感 ALS（`ambient_light` `msg_id=1025` 纯整数 IEEE-754 毫勒克斯解码 + IIR 防抖滤波，过滤 NaN/负值/`>200000 lux`），全程 0 内核 FPU、WC 内存全走 `wcZero/wcCopy* + dsb sy`。
- **运行时 `60Hz / 120Hz` 省电切换（`kern.unixnu_vsync_hz`）**：
  - `UniXNU/drivers/GopFramebuffer` 新增 `NativeVsyncPolicy.h` 与 `NativeLegacyDisplay` 软/IOMFB VSync 节拍限频（60Hz 时隔帧放行硬件 VBlank，**绝不重初始化或断电 DSI 面板**），新增 ASan/UBSan 单测 `tests/babylon_vsync_host_test.cpp`（4/4 套件、36 项检查）。
- **原生 Clamshell 合盖切屏（`kern.unixnu_babylon_clamshell=0|1|2`，默认 `1`）**：
  - `NativeLegacyDisplay::setMainPlugged(bool)`（强导出 `native_legacy_set_main_plugged`）提供零 PM 耦合主屏热离线（方案 B）；`LegacyDisplayProbe.cpp` 强绑定 `IOPMrootDomain::setClamShellSleepDisable(true, 0x10u)` + `kIOPMClamshellClosed/Opened` 实现不休眠原生合盖（方案 A），由 `babylonOuterBlitThread` 执行严格三步 make-before-break（先上外屏 → 满 250ms 隐内屏 → 展开先复原内屏满 500ms 再下外屏）。
- **新增 sysctl 一览（`BootDiagExport.c`）**：`kern.unixnu_babylon_sensors`、`kern.unixnu_babylon_hinge`、`kern.unixnu_babylon_orient`、`kern.unixnu_babylon_als`、`kern.unixnu_babylon_auto_fold`（`0|1` 运行时免重启开关）、`kern.unixnu_babylon_clamshell`（`0|1|2`）、`kern.unixnu_vsync_hz`（`60|120`）。

### 2. 用户态联动与零抢跑优化（`BabylonTouchControl` + `babylon-screen`）
- `OPDTelemetryBridge` / `OPDPopoverView` / `OPDSettingsViews` / `OPDHardwareMonitorView` 接入 60/120Hz 省电切换、实时光照 ALS 自动亮度、铰链角度与合盖自动切屏开关、四向自动旋屏同步。
- **消除合盖多次重排**：当 `kern.unixnu_babylon_clamshell != 0` 且处于仅外屏/仅内屏（`mode == 1 / 0`）时，`OPDTelemetryBridge.mm` 与 `tools/babylon-screen.c` 不再抢跑调用 `CGConfigureDisplayOrigin` / `CGSConfigureDisplayEnabled`，交由内核 Clamshell/Hotplug 单次完成（仅在外屏成唯一主屏且分辨率非 `540×1260` 时补一次纯 `CGConfigureDisplayWithDisplayMode` + `kCGConfigureForSession`）。

### 3. Wave 2B 关键踩坑速查
- **`__PRELINK_TEXT` 字符串预算**：`BootWatchdogPolicy.c` / `BootDiagExport.c` 新增日志与 sysctl 描述字符串须显式置于 `__DATA_CONST,__const`（`BDE_DC`），避免挤占 `__PRELINK_TEXT` 导致链接失败或越界。
- **SkyLight `CGSConfigureDisplayEnabled` 返回 `1001`**：`CGSConfigureDisplayEnabled(cfg, d, true/false)` 必须是独立单操作事务（不能与 mode/origin 混在同一 `CGDisplayConfigRef`），且仅当目标屏幕当前处于相反 active 状态时才可调用，且全程使用 `kCGConfigureForSession` 绝不写 `displays.plist`。
- **内屏自动旋屏 90° 偏移**：MIX Fold 3 内屏原生 `0°` 对应加速度计 `+X` 向上（铰链水平），因此在 `BabylonSensorsProto.h` 设默认 `rotOffset = 1u` 对齐四向物理朝向。
- **黄金内核备份**：Wave 2B 全功能实机验收内核备份位于会话 scratch 目录 `boot-wave2b-verified.img`（SHA-256 `b6bf0284...`）。

---

## 六、Wave 3：上游同步、UFS/Wi-Fi/Clamshell 稳态根治、外屏直触与护眼背光（实机已验收）

- **最终实机验收产物**：`boot.img` SHA-256 `f7ebc50b919084f5c7500d96c6dbfc54203da6d955f99aabdd43eef8ad70b392`（`71,409,664 B`，`dpu-scanout=0`、`data.dbr` 与 Data UUID `47C209D2-944C-496B-8FDA-26E47912A431` 均严格未动）。

### 1. 上游同步与子模块锁版
- **`UniXNU` (`ee123c6`)**：无损同步上游 `e7b934c`（含 CoreFP `libc++_shared.so`、原生 ARM64 crypto/v4 payload，移除已合入上游的 `babylon-arm-crypto-isar0.patch`），完整保留 `f1b65ca` `timebase-user` `cshash` 重验补丁与 BTM `AssociatedBundleIdentifiers`；`BootWatchdogPolicy.c` 启用 `kernel_stack_pages=2`（32 KiB 内核栈）。
- **`NativeMetal` (`6742862`)**：基于上游 `82c2454`（PR #78/#79/#80/#82，cache v12）无损 rebase 全部 4 项 Adreno 740 实机修复（Chrome 159 `loop_iv_sr` SSA dominance、Weather `DEPTH_MIPMAPPED`、UBWC 4.0 compute sync、`droplets_fragment` FP16 FTZ `air-to-nir-v116-*`）。
- **`GopFramebuffer` (`c4d08ee`) & `ArmCpu` (`bf69cd0`)**：`GopFramebuffer` 基于上游 `8bb92fc`（PR #19）无损 rebase 60/120Hz VSync 与主屏热插拔，引入统一原子 `effectivePanelOff` 状态机；`ArmCpu` 补齐 GICv3 `ICENABLER` + RWP 安全 SPI 屏蔽/迁移。

### 2. UFS WriteBooster `0x0f` 400ms 卡顿根治（`ShengUfs @ f3f6848`）
- 合并上游 PR #227 栈溢出修复；彻底禁止内核置位 `0x0f`（`fWriteBoosterBufferFlushEn`），开机检测到 UEFI 残留 `0x0f=1`（`0x7`）时主动 `CLEAR_FLAG(0x0f)` 清零回 `0x5`（`wb_flags=1/0/1`，消除 SLC 前台刷写卡顿）。
- 新增只读 sysctl **`kern.unixnu_ufs_hw_diag`**（池化查询，实时输出 `HCS/UEC/AHIT/Gear/Lanes/WB flags/wb_avail/wb_curr/wb_boot`）。

### 3. Clamshell 合盖提速、不误黑外屏与外屏直触体验
- **合盖提速与稳态**：`BabylonSensorsProto.h` 铰链防抖 `dwellMs` `300 → 120ms`；`LegacyDisplayProbe.cpp` 过渡态轮询 `60 → 20ms`、Clamshell 外屏等待 `250 → 80ms`、展开宽限 `500 → 150ms`；通过 `effectivePanelOff` 保证 Clamshell 仅隐内屏时**不停大核/不进假息屏**，且 `LegacyDisplayProbe.cpp` + `AppleARMBacklight.cpp` 仅在 `native_legacy_panel_off != 0` 或真休眠时允许给外屏 `DSI1` 写 `DBV=0`，根治内屏 blank 误灭外屏。
- **外屏直触与顺滑度（`ShengHidInput @ 1d1ce05` + `HidInputProbe.cpp` + `TouchProbe.cpp`）**：外屏 HID 设 `Built-In=false` + `displayRotation=0` 阻断内屏旋屏串扰；内外屏活跃触控轮询提至 250Hz（`4ms`），`kModeTrackpad` 接入 Touch Boost；`OPDTelemetryBridge.mm` 与 `babylon-screen.c` 补齐内屏禁用防黑屏自愈兜底。

### 4. Wi-Fi 长稳与 OLED 物理线性护眼背光
- **Wi-Fi（`WifiProbe.cpp` + `WifiNet.cpp` + `Ath12kWifi @ 4decb03`）**：合入 PR #228 MHI M3 唤醒等待；`WifiProbe.cpp` 移除无锁 `pPoll()` rescue、强化 `msiIrq()` 8 轮排空 + `dsb sy` + 回读，并将 `msiReclaimStuck()` 收紧至 `ms >= 250u` + `armcpu_spi_mask(32+141)` 保护。排查发现 `Ath12kWifi` 上游 PR #23 HWDP 隐藏 vdev 在关开 Wi-Fi/扫描抢占时漏调 teardown 导致固件死锁，本轮精准回退至稳定版 `4decb03`（保留 `backup/wave3-*` 分支备查）。
- **OLED 物理线性 DBV 与双屏同步（`AppleARMBacklight.cpp` + `LegacyDisplayProbe.cpp`）**：改由 `calcMilliNitsForLevel()` 线性映射 12-bit DBV（开机无条件写入默认护眼 `level=1200` / `DBV 0x13c ≈ 38 nits` 覆盖 UEFI 100% 满亮），`DSI0` 与 `DSI1` 统一走 `babylon_oled_current_dbv()`。
- **`BabylonTouchControl` 省电与交互优化**：后台静态功耗压至 `<0.5% CPU`，新增 Pro 方向键、亮度记忆与屏下光感（ALS）自发光扣减校准。

### 5. 休眠唤醒全链路与 ADSP 并发启动收口修复
- **合盖休眠唤醒外屏秒亮（`AppleARMBacklight.cpp`）**：新增原子标志 `gOuterDarkened` 与 `currentOledDbv()`；休眠/双屏全灭（`gSystemAsleep != 0 || native_legacy_panel_off != 0`）给 `DSI1` 写 `DBV=0` 后置 `gOuterDarkened=1`，唤醒时即使 Clamshell 内屏 `level` 仍为 `0` 也由 `sendOledDcs51()` / `wakeFired()` / `sheng_backlight_display(true)` 自动写回非零 `currentOledDbv()`，彻底消除合盖睡醒黑屏。
- **内外屏触摸休眠静默与唤醒硬复位（`TouchProbe.cpp`）**：外屏 `secFtsThread()` 与内屏 `ftsEventLoop()` 在 `sheng_system_sleeping || native_legacy_panel_off` 时自动清零 `contact[]` 发布抬指并 `IOSleep(50)` 停止 SPI 轮询；从休眠醒来执行硬件复位（外屏 GPIO 13 / 内屏 `ftsReset`）+ `ftsConfigureSpi4` + 等 `Ready` + `ScanOn`；收到 `kFtsEventError` 立即释放全部触点防幽灵 `cid=0` 按死，连续错误 `>=3` 自动硬复位自愈。
- **传感器 Sleep/Wake 闭环与单帧静止确认（`ShengSleep.cpp` + `BabylonSensors.{h,cpp}`）**：强符号接入 `babylon_sensors_set_sleep(1/0)`，休眠即停 `accel`/`orient`/`als` 高频流防灌爆 `IPCRTR` 16 KiB FIFO，唤醒后异步恢复高频流并对 `hinge_angle`/`digital_hall_switch` 等 `on-change` 传感器执行 `disable -> 50ms -> enable` 强制重订阅；新增 `hingeFilterTick()` + 130ms 异步确认线程（并补齐 `babylon_orient_host_test.cpp` 单测），修复睡醒展开盖子不切内屏。
- **ADSP 偶发拉不起根治与实时观测（`AdspFirmware.c` + `AdspProbe.cpp` + `BootDiagExport.c`）**：`AdspFirmware.c` 用原子 CAS 懒初始化 `IOLock *gModemLock` 串行化 `modem:` FAT 读取并透传底层 `EIO`，彻底根除 `AdspProbe` 与 `FingerprintProbe` 并发踩踏共享 4 KiB 块缓存 `gPart->block[4096]`；`AdspProbe.cpp` 将 `QCOM_SCM_V2_EBUSY` 重试放宽至 60 次（1.8s）并在启动失败时支持幂等重试最多 2 次；`BootDiagExport.c` 在 `kern.unixnu_babylon_diag` 末尾新增实时 `adsp:` 诊断行。

---

## 七、Wave 4：SM8550 DPU 9.0 内外双屏 120Hz 零拷贝直扫 + UEFI 270° 旋转（实机已验收）

- **实机全绿验收产物**：
  - `boot.img` SHA-256 `99550345b40580903c25de44cacd1451594deafb2181daf92493f56cc1782196`（`71,417,856 B` / `68.11 MiB`，`data.dbr` 与 Data UUID `47C209D2-944C-496B-8FDA-26E47912A431` 均严格未动）
  - `SILICIUM_UEFI.fd` SHA-256 `44042001cadb8bbefafac3c3b6648fa23a67e04c723f907d325ca77d7ebd33cb`
  - 实机首测实证：`dpu-direct: en=1 trip=0x0 smmu=80000003 fsr=400 flips=2253 late=0 boot=1 outer=1/0x0/373/0/1`（内屏 `VIG0+VIG1/CTL0` 2,253 帧 + 外屏 `VIG2/CTL1` 373 帧全零拷贝，0 迟帧、0 熔断、0 slow swap）。

### 1. 双屏硬件直扫架构（`GopFramebuffer @ bed0b0f` + `ShengDpu9Backend.cpp` + `board.toml`）
- **Phase 1 — 内屏零拷贝直扫（`VIG0+VIG1 / CTL0`）**：`board.toml` 启用 `dpu-scanout=2` + `ca-fb-8bit=1`，动态读取真实内屏 boot FB 基址/步幅（`0xb8000000` / `0x21c0`，修复原硬编码 `sheng` `0x2fa0`）；SMMU Bank 3 `CB_FSR` 故障掩码修正为 `0xc00001feU`（忽略 AArch64 正常态 `FORMAT=0x400`）。
- **Phase 2 — 外屏零拷贝直扫（`VIG2 / CTL1`）**：双实例 `NativeLegacyDisplay` 完整解耦，独立划分 MDSS SMMU 槽位（内屏 `slot 0..3`，外屏 `slot 4..7`，零冲突）、独立 `gScanReturn[2]`/`gSnapshotPin[2]` 与外屏统计 `native_legacy_outer_direct[14]`；外屏固定走 `VIG2 (0x8000)` + `CTL1_FLUSH (0x16018, mask=0x4)` + `bootIova=0xb8fc9900` / `bootStride=0x10e0`，并关闭外屏 `gopFenceIrq` 不抢占内屏单例 Adreno `gDisplayWatch`。

### 2. 五项 Fail-Closed 护栏与可观测性（`LegacyDisplayProbe.cpp` + `ShengSleep.cpp` + `BootDiagExport.c`）
1. **合盖/展开/电源/镜像四路旁路解耦**：拆出独立 `gDirectFoldBypass` / `gOuterDirectFoldBypass` / `gDirectPanelOffBypass` / `gDirectMirrorBypass`；合盖（`mode=1`）在 `DSI0 DCS 0x28` **前**先归位内屏并等待 `CTL0_FLUSH`（≤20ms）再解禁外屏，展开（`mode=0`）在 `DSI1 DCS 0x28` **前**先归位 `VIG2` 等待 `CTL1_FLUSH`（≤20ms），Mirror/Both（`mode>=2`）双屏同步切回线性拷贝，防 Command Mode OLED 停 TE 引起 SMMU UAF。
2. **预排管线全拦截**：`abortStagedToFallback()` 统一在 `tryStageNext`/`flipStagedNow`/`advanceStagedFence`/`fenceTick`/`snapshotLocked`/`latchTick`/`kickOnce` 全路径严守 `directAllowed()`，杜绝熔断后预排帧穿透。
3. **唤醒强刷全量布局**：`ShengSleep.cpp` 休眠前对称 `prepare_panel_off`，唤醒/展开自动清 `hasLayout` 强制首帧全量重编 SSPP/CTL。
4. **三级一键熔断与热开关**：`kern.unixnu_dpu_direct=0|1` 运行时免重启双屏热切直扫/拷贝；硬件侧对 UBWC 错误（仅在 `SRC_OP_MODE & 1` 门控下检查，防线性误报）、连续 latch 超时或 SMMU `CB_FSR & 0xc00001feU` 自动永久回退拷贝。
5. **实时诊断 & Gate D 门禁升级**：`BootDiagExport.c` 在 `kern.unixnu_babylon_diag` 新增 `dpu-direct:` 含 `outer=` 实时统计；`scripts/preflight_audit.py` Gate D 升级为校验唯一 `dpu-scanout=0|1|2`，且启用 `dpu-scanout=2` 时强制要求同存 `ca-fb-8bit=1`。

### 3. UEFI 启动菜单 270° 旋转（`UniXNU @ cbf5f83`）
- `board.toml` 新增 `boot_menu_rotation = 270`，配合 `UniXNULib`（`Ui.c` / `UiOcLike.c`）`MapRotRect` + `UniXNUUiBlitBuffer` 像素转置，在不改动 `uefi-sheng` `SimpleFbDxe` 物理 GOP（`2160×1916 / 0x21c0`）的前提下实现内屏启动菜单正立显示。

---

## 八、侧边指纹全链路集成与 270° 纯黑独立双系统（RC4 → RC5，实机已验收）

- **侧边指纹全链路（`UniXNU-babylon @ 4399168`）**：
  - 集成 `fpc1020` 侧边指纹至 `BabylonTouchControl` 卡片、九宫格锁屏（`BabylonUnlock`）以及 macOS 系统管理员授权弹窗（PAM + 触摸解锁守卫 + PIN 切换九宫格键盘），零修改 `displays.plist`。
- **独立 `boot_a` 双系统架构（`UniXNU-babylon @ 14d39a5`, `UniXNU @ 3df5e68`/`4e6c727`, `DarwinBoot @ 8ea8737`, `uefi-sheng @ ae9cf8ef`）**：
  - **`babylon-selector` + `pack_dualboot_babylon.py`**：组合原厂 HyperOS `boot_a`（`pack_dualboot_babylon.py --verify` 校验 100% 字节一致还原）+ 零重定位 AArch64 `babylon-selector` + `SILICIUM_UEFI.fd` + `UNXNFAT1` macOS ramdisk；采用纯 SPMI `SDAM 0x7149/0x7148` 读写启动标志切换系统（不依赖 UFS/GPT 写入）。
  - **270° 纯黑 Apple Startup Manager**：Canopy 无边框 `MacOS` / `HyperOS` 双官方图标选择器，`SHENG_QUIET_BOOT=1` 隐藏 Project Silicium 开机画面、串口文本刷屏与 3 秒 BDS 等待；`-noprogress` 配合修补 `kernel.macho` Stage 1/2 入口探针为 `mov x1, xzr`（`0xaa1f03e1`），实现纯黑居中正立白苹果零色块过渡。
  - **防重启回退 Fastboot 修复（`UniXNU/package/UniXNUPkg/Library/UniXNULib/Boot.c:166`）**：进 `RunXnu` 前调用 `UniXNUClearRebootReason()` 清除 `fastboot reboot` 遗留的 `SDAM 0x7148 = 0x04` 标记，确保 macOS 内重启正常回到 270° 双系统选单。
  - **分区扩容**：完成 macOS 315 GiB APFS Data（UUID `47C209D2-944C-496B-8FDA-26E47912A431`）+ HyperOS 128 GiB 双系统分区。

---

## 九、全功能对齐（Wave 1–4，RC5 `boot_a` 正式落盘验收）

- **最终正式镜像**：`scratch/boot-dualboot-babylon-315g-rc5.img`（`115.57 MiB <= 192 MiB`，SHA-256 `222e648d389bfd9ad72c1a3eaa2a05ff2de260fd081fd53161958ba74f7f7034`）
- **最终本地提交（38/38 仓库 CLEAN，Gate A 89/89 + Gate C 10/10 + Gate D ALL PASS）**：
  - `UniXNU/drivers/GopFramebuffer @ 083b3cd`
  - `UniXNU @ 4e6c727`
  - `UniXNU-babylon @ fcd437e`

### 1. Wave 1 — 用户态增强与麦克风 RNNoise 实时降噪
- **ALS 自动亮度（`BabylonAlsCurve.h`）**：纯 C++17 OLED 自发光扣减、EMA `α=0.35`、`±18%/±6 lux` 迟滞死区、切屏重置与 90s 手动优先保护（Gate C 4/4 PASS）。
- **自动旋屏 & AirDrop（`awdl0`）**：息屏自动停轮询（待机 CPU `0.4%`，零触碰 `displays.plist`）；零 sudo 三态 AirDrop 开关（`Off/Contacts/Everyone`）+ `SIOCGIFMEDIA` 实时状态。
- **麦克风 RNNoise 实时降噪（`hal/rnnoise/`, `hal/ShengAudioMicDenoise.h`）**：嵌入 BSD-3-Clause 48 kHz/480-frame Xiph RNNoise，静态 4096-sample FIFO 实现 **RT 音频线程 0 malloc / 0 lock**，通过持久化 CoreAudio 自定义属性 `'mcdn'` 开关，关闭时 bit-exact 直通（Gate C 3/3 PASS）。

### 2. Wave 2A & 2B — SM8550 DPU 9.0 双屏硬件夜览 & USB-PD 快充加固
- **双屏硬件夜览（`GopFramebuffer @ 083b3cd`, `ShengDpu9Backend.cpp`, `scripts/legacy-display-26C5035r.json`）**：
  - 精确对接 macOS 27.3 `CoreBrightness` 调用链：IOMFB vtable slot 309（`set_matrix`, `disc=0x8901`, `location == 9`, S31.32 补码）与 slot 314（`setBrightnessCorrection`, `disc=0x15d0`），严格拒收初始化全零/奇异矩阵；
  - 严格对齐 SM8550 DPU 9.0 硬件布局：`DSPP0..3 = 0x54000..0x5a000`（步长 `0x2000`）、PCC v4.0 `+0x1700` **Qualcomm SDE 按输入通道分组偏移**、18-bit 二补码 S3.15、内屏 `DSPP0+1/CTL0` 与外屏 `DSPP2/CTL1`、中性灰直通旁路（避免暖启关闭夜览时反色变冰蓝）、异步 VSync 锁存与 3 次失败自动熔断回退 `OP_MODE=0`（Gate C 7/7 PASS，导出 `kern.unixnu_dpu_pcc`）。
- **USB-PD 快充与唤醒重认证（`ShengChargeAuth.{h,c}`, `ShengBattmgr.{h,c}`, `ShengBattery.cpp`）**：拉长冷插 `pdo2 (8s)` / `svid (5s)` 窗口、补齐 `sheng_charge_auth_wake()` 与标准 PD ICL 提升至 3A，100% 保留 `XM_PROP_SMART_CHG` 80% 硬件旁路限充。

### 3. Wave 3 — SM8550 Spectra 680 四摄内核驱动、散聚 SMMU DMA 与 3×3 全分辨率 ISP
- **工厂传感器表与电源红线（`BabylonCamSensors.h`, `BabylonCamPower.h`）**：解析本机 HyperOS 传感器模块生成纯 `constexpr` 寄存器表（零 vendor blob 入库）；共享轨 `bobb1`（麦克风偏置）、`smpg4`（UFS/Wi-Fi/BT）、`ldoe1`/`ldoe3` 强制标记 `shared=1` 永不断电。
- **四摄实机探测与 eGPIO 根因修复**：
  - 内屏前置 `FrontInner OV20B` 复位 `GPIO 42` 与外屏前置 `FrontOuter OV20B` `CCI1/M1` `GPIO 208/209` 均属 SM8550 TLMM **eGPIO**（`BIT(11)` 存在位 → 必须置 `BIT(12)` `egpio_enable` 归属 APPS 域，否则归 Island 域导致无复位/无 I2C 应答）；
  - 修复后四摄全部实机探测通过：`uw=0d42`、`fi=2042`、`fo=2042`、`rm=0800`。
- **L3 散聚非连续 SMMU DMA（`BabylonCamL3.h`, `BabylonCamera.cpp`）**：
  - 根治运行后内存碎片导致的 `l3Err=54`：`3×7 MiB` ping-pong DMA 缓冲改用 `kIODirectionInOut | kIOMemoryPageable` 非连续分配，`l3CollectSlotScatterRanges()` 自动合并物理段映射至隔离 `apps_smmu` 4 KiB 页表（96 KiB 页表池常驻复用），配合 `CSIPHY` 分传感器 `settle_cnt`（OV20B `0x1c` / OV13B10 `0x24`）、SOF 预排防撕裂及 1.0s 卡流快速 CSID/VFE-lite0 自恢复（`smmu=0` 零故障）。
- **L4 全分辨率软件 ISP + 降噪锐化 + 方向纠偏（`BabylonCamCore.h`）**：
  - 从 2×2 超像素升级为**全分辨率逐像素 3×3 双线性 Bayer 解马赛克**（32×32 分块缓存友好原地 `0/90/180/270°` 旋转 + `mirrorX`，3 KiB 静态 `IspLutRgb` LUT），叠加 UV 3×3 二项式色度降噪与 Y 平面 2 行滑窗保边降噪+轻度锐化（`|diff|<=7` 平滑去颗粒，`|diff|>7` 轻度提锐）；
  - `OV13B10` 切 30fps（VTS `0x0c66`）+ `OV20B`/`OV13B10` 双传感器原子 Group Hold（`0x3208`）AE（满量程 `15.5x` 模拟增益 + 最高 `4x` ISP 数字增益），固化默认 `rotFront=3, rotRear=1, flipFront=0, flipRear=1` 并支持 `kern.unixnu_babylon_camera` 运行时热调（Gate C 14/14 PASS）。
- **macOS `CMIOExtension 1.0 (2)` 与随开合自动切前置（`tools/BabylonCamera/`, `BabylonTouchControl`）**：
  - 3 个 `arm64` CDHash 追加进静态 `owner-trust.bundle`（module #5），在 **SIP 开启**下原生激活并免除 AMFI `-413`；
  - 扩展内置 2.0s 启动宽限 + 2.5s 双缓冲真实帧保持消除闪彩条；`BabylonTouchControl` 新增前置 **`自动` / `内屏` / `外屏`**（默认 `自动`），实时跟随铰链开合通过跨 UID `notifyd` 热切换内外屏前置镜头（Gate C 7/7 PASS）。

### 4. Wave 4 — 内核原生真·原彩显示（True Tone，`babylon-truetone=1`）
- **偏红根因实证**：无 Color-ALS `IOHIDEventService` 时，macOS `CoreBrightness` 开启 True Tone 会死锁在静态 `whitePointD50XYZ`（`5068K` → `gray=1000,846,682`），导致画面持续偏红。
- **ADSP 光谱融合 + 内核 `BabylonAlsService`（`BabylonColorAls.h`, `BabylonSensors.cpp`, `BabylonAlsService.cpp`, `hid-eventservice-26C5035r.json`）**：
  - 订阅 MIX Fold 3 三颗出厂标定 AMS 光谱芯片与融合通道（`dual_cct` / `cct_front` / `cct_front_sec` / `cct_back`），纯整数普朗克/昼光轨迹查表 `2000K..10000K` → CIE `xy` → `XYZ`（`Y=lux`，零 FP/NEON 的 0-ULP `packMilliToIeee754Double`）+ `<5 lux` 暗光色度冻结；
  - 经 `build-gop-legacy-display-27.py` 严格校验 `IOHIDEventService` 326/326 PAC vtable 槽位并包裹 `OSMetaClass::preModLoad`/`postModLoad`，发布 `AppleSPUVD6286` 契约属性（`PrimaryUsagePage=0xFF00, PrimaryUsage=4, crgb=1, Built-In=true, ALSSensorType=7`）并直接派发 `IOHIDEvent::ambientLightSensorEvent`（`ColorSpace=1`, `X/Y/Z`, `CCT`, `Lux`），无需守护进程与 TrustCache 变动，实机 `CoreBrightness` 实时跟随环境色温平滑自适应（Gate C 4/4 PASS，导出 `kern.unixnu_babylon_als_color`）。

### 5. Wave 1–4 新增关键踩坑速查
- **XNU Late `OSMetaClass` 注册必包 `preModLoad`/`postModLoad`**：任何晚初始化的 C++ `IOService` 调用 `__GLOBAL__sub_I_*.cpp` 若漏包 `OSMetaClass::preModLoad(g_kernel_kmod_info.name)`/`postModLoad`，会在 `registerService()` 触发 `autda` PAC panic。
- **DPU 9.0 PCC 禁止动态开机参考矩阵求逆**：若开机时夜览已开，拿开机矩阵做 `M * inv(B)` 会导致关闭夜览时反色变冰蓝；必须直接施加 `location=9` 矩阵并配合中性灰直通旁路。
- **`__PRELINK_TEXT` 空间红线**：大型传感器表、CSIPHY 寄存器表和诊断格式串必须标记 `__attribute__((section("__DATA_CONST,__const")))`，避免溢出预链接代码段。

---

## 十、RC6-v2：上游全仓同步、六大功能升级、Gamma-2.2 原彩补偿与 IMX800 C-PHY 主摄（`boot_a` 正式落盘）

- **正式落盘双系统镜像**：`scratch/boot-dualboot-babylon-315g-rc6.img`（`121,376,768 B` = `115.75 MiB <= 192 MiB`，SHA-256 `115846990963863883795b1c58710ccedf4157f1402d2d23789f55a05de387ef`，内嵌 `SILICIUM_UEFI-rc6-quiet.fd` `a03bc336...`、`kernel.macho` 封签 `a219a023...`、`kernel.macho.gpuaddon` `2fcc4d8e...`、`kernel.macho.trustcache` `e5b803be...`）。

### 1. Wave A — 上游大同步与无损 Rebase
- **`UniXNU` (`c0748a3` + babylon)**：合入 PR #399（`clt`/手势/Music fMP4、上游 `macos-materialize-library-apple.patch` 替代板级重复补丁）、PR #403（swap-in I/O tier boost）、PR #406/#408（`XnuPrelink @ c9082c9` `__NATIVE_RODATA` 溢出修复）与 `AppleKeyStoreState @ 22556ae`（`systemKeychain` `-6` 豁免），0 diff 保留全部 Canopy/270°/SPMI/BTM/`Boot.c:166` 改动。
- **驱动子模块同步**：`NativeMetal`（rebase 于 `24d1597` PR #84–#88 + A740 UBWC 4.0 compute sync + `MTLViewport [0,1]` 深度钳位）、`GopFramebuffer`（rebase 于 `53f49cd` PR #18 `protectionBits()->0` + Gamma-2.2 补偿）、`DarwinBoot`（rebase 于 `28bf7ae` PR #12/#13 32 MiB 对齐 + 交接缓存刷写）、`ArmCpu`（`3857f39` PR #14 外屏活跃保底）、`ShengUfs`（`c58d428` PR #21 16K `PAGE_SIZE` 对齐）、`QcomIris`（`d037ff9` PR #1–#3 AV1/VP9 + `PICTURE_NOSHOW`）、`QcomDwc3`（`ba6303b` PR #3/#4 DP Alt-Mode/UCSI PPM）、`QcaBluetooth`（`2e10ce0` 16K `--pagesize`）；安全保持 `Ath12kWifi @ 4decb03`（规避 PR #23 HWDP 漏拆死锁）。

### 2. 六大 RC6 功能 + 两项实机根因精修（RC6-v2）
1. **硬件视频编解码 + `NativeMetal` Viewport 钳位（`QcomIris`, `NativeMetal`）**：打通 SM8550 AV1 / VP9 / HEVC / H.264 硬解与 AVC / HEVC Iris 硬编（`VtParavirt` 4 MiB `IOSharedDataQueue`、码率/GOP/帧率/强制关键帧 `HFI_PROP_REQUEST_SYNC_FRAME`）；`NativeAdrenoMetalV2.mm` 增加 `MTLViewport` 有限 `[0.0, 1.0]` 深度钳位。
2. **USB-C OTG 运行时开关（`BabylonUsbOtg.h`, `QcomDwc3.cpp`, `ShengBattery.cpp`）**：冷启默认关闭，通过 `kern.unixnu_babylon_otg=0|1|2` 切换（`0` 关闭、`1` USB 2.0 + 5V、`2` 实验 USB 3.x + 5V），内置 USB-PD/MiPPS 快充互锁与 10 分钟空载自动关断。
3. **一键重启 HyperOS/Fastboot 与 Boot Guard（`BootReset.c`, `BabylonBootGuard.h`）**：新增 `kern.unixnu_babylon_reboot=hyperos|macos|fastboot`（写 `SDAM 0x7149/0x7148` 并有序重启，保留默认 `MacOS`），配套 PMIC SDAM Boot Guard 计数与 WindowServer 前 120s 看门狗自动解武装。
4. **OLED DSI 5-Lane ULPS 真低功耗休眠 + 3s 锁屏宽限（`BabylonOledUlps.h`, `ButtonProbe.cpp`, `LegacyDisplayProbe.cpp`）**：支持按 Clamshell 活跃屏精确进出 `0x28 -> 0x10 -> ULPS` / `ULPS exit -> 0x11 -> 0x29 -> DBV`（合盖亮外屏时绝不对活跃外屏进 ULPS），并新增 3 秒锁屏过渡宽限防误触。
5. **50MP 后置主摄 `IMX800` C-PHY 3-Trio + `DW9800V` AF（`BabylonCamL3.h`, `BabylonCamPower.h`, `BabylonCamera.cpp`）**：严格对齐 MIX Fold 3 `qcom,csiphy-v2.1.2-m18` 7 步序列（36 项 `datarate_212_3p0Gsps` `settle=0x20` + 69 项 `csiphy_3ph_v2_1_2_reg`，末尾释放 `0x1000=0x0E` 复位）+ `CSID-lite0 BIT(24)` C-PHY + `1920×1440` RAW10 3.3 MiB SMMU 零拷流 + `CCI1 M0` `DW9800V` 音圈马达，四摄全部实机出流。
6. **`DarwinBoot` 每机唯一身份（`DeviceIdentity.h`, `Entry.S`, `DarwinBoot.c`）**：支持 `ID_AA64ISAR0_EL1` 探测 + `mrs x2, RNDR`（`0xd53b2402`）自动生成持久化 `IDENTITY.BIN`，并严格保留已有非零 `unique-chip-id`（绝不覆写已存在的本机 ECID，无缝保护 Apple ID/Keychain 会话）。
7. **原彩 / 夜览 Gamma-2.2 物理 OLED 补偿（`GopFramebuffer/NativeDpuPcc.h`）**：解决 `CoreBrightness` 线性光矩阵直接作用于 Gamma-2.2 像素导致 `0.761^2.2 = 0.547` 过度偏黄的物理根因；新增纯整数 65 点 Q16.16 `linearToGamma22Q16()` 与按行灰度缩放 `applyGamma22Compensation()`（`4859K (1000,890,761) -> (1000,948,883)`、identity 精确旁路），使实际发光 `M_gam^2.2 == M_lin` 对齐真机 MacBook Pro。
8. **`BabylonTouchControl` 流畅度与触控板修复（`tools/BabylonTouchControl/`, `ShengHidInput/TouchGestureCore.h`）**：主设置窗切换为原生 AppKit `NSSplitViewController`、修复 `OPDFocusMonitor` 后台自进程 AX 竞态、虚拟键盘 `AVAudioEngine` 按需启停、取消停靠键盘自动改前景窗、强化虚拟触控板防抖与 `OPDHidBridge.mm`（`0x9969`）四指显示桌面修复。

---

## 十一、RC7：内核 4-Slice 并行 ISP、纯内核 Virtual UVC 1.1、SM8550 UFS Rate-A HS PMC 与 `__TEXT` 门禁防线（`boot_a` 正式落盘）

- **正式落盘双系统镜像**：`scratch/boot-dualboot-babylon-315g-rc7.img`（`121,397,248 B` = `115.77 MiB <= 192 MiB`，SHA-256 `8860d4fefcb3ac2c00c1f0860f95c0aa2c1a4aec07b608a8b1abb59aaa597427`，内嵌封签 `kernel.macho` `7f239e50...` 11 根段 / 0 `__NATIVE_RODATA` / `hmac_off=0x372216`、复用 RC6 静音 UEFI FD `a03bc336...`、`gpuaddon` `2fcc4d8e...`、`trustcache` `e5b803be...`）。独立冷启 `boot_a` 全项实测通过。

### 1. 内核 4-Slice 并行 ISP（`BabylonCamCore.h`, `BabylonCamera.cpp`, `BabylonCameraAbi.h`）
- 维护 3 个常驻 `kernel_thread_start` worker + 调用线程 = 4 片并发（`IOLockSleep`/`IOLockWakeup` + 单调 `generation` / `doneMask` 同步，零每帧堆/线程分配，纯整型 `-mgeneral-regs-only`，0 `___chkstk_darwin`），同时加速新 UVC `YUY2` 与现有 SPSC ring `NV12`/`BGRA`，实机帧处理时间压至 **`11.6 ms/帧`**。
- 偶数行边界切片（`computeIspSliceRange`）+ 24 KiB 静态 `IspPostHalo` 内部交界行快照 + 预计算 `mapX`/`mapY` 坐标 LUT，确保 Stage 2（NV12 3×3 UV 去噪 + NV12/YUY2 4 邻域 Y coring 锐化）全 4 种旋转+镜像组合下与单线程 **100% bit-exact**，完整保留 RC5/RC6 实机四摄方向默认值。

### 2. 纯内核 Virtual UVC 1.1 三摄原生接管（`BabylonVirtualUvc.cpp`, `BabylonUvcProto.h`, `build-babylon-uvc.py`, `usb-uvc-26C5035r.json`, `BootWatchdogPolicy.c`）
- 移植 `upstream/main` `4c68819` 的 PAC 虚表子类化框架（校验 `385` HC + `343` Port 槽位，直连 `BabylonCamera.cpp`、零 `QcomCamera` 依赖），在 **SIP ON** 下由 Apple 原厂签名 `UVCAssistant.systemextension` + `cameracaptured` 原生接管（`BootWatchdogPolicy.c` 不再禁用 `com.apple.cameracaptured`），无需任何第三方 CMIOExtension。
- 按物理探测结果动态暴露 3 个标准 USB 2.0 HS UVC 1.1 Bulk-IN 端口（`1280×720 YUY2 BT.709 @ 30fps`，64 KiB 29 包/帧）：Port 1 (`0x8552`) 后置超广 `OV13B10`、Port 2 (`0x8551`) 后置主摄 50MP `IMX800`、Port 3 (`0x8550`) 前置 **Auto Follow-Fold**（运行期经 `babylon_fold_closed` 自动切换内/外屏 `OV20B`，最后枚举利用 IOKit LIFO 自动成为 `systemPreferredCamera`）；实机 `kern.unixnu_babylon_uvc` 达 `stage=11 ports=3 devs=3 pipes=6`。
- 内置启动加固（`BabylonCamera` 注册后 `IOSleep(5000)` 错开 `UsbProbe`/`IOPMrootDomain` 初始化；`ctrlCompleterEntry` 先于 `super::start()` 启动）、500 ms Bulk-IN 空闲自动下电与无丢 URB 退出重检、互斥 CSID/VFE 交接，以及 `babylon-uvc=0` 逃生阀。

### 3. SM8550 UFS Rate-A HS-G4/G3 Fail-Safe PMC 与遥测增强（`ShengUfs/HsPowerMode.h`, `NativeUfs.cpp`）
- 修复 `native_ufs_hw_diag_text()` 误读 `PA_MAXRXHSGEAR (0x1587)` 为 `PA_RXGEAR` 的缺陷，现输出真实 `PA_TXGEAR (0x1568) / PA_RXGEAR (0x1583)`、`maxgear`、`conn`、`series`、`cfg1`、`param0`、`gcc=txs0/rxs0/rxs1/aux` 与 `pmc` 状态；实机采集到 MIX Fold 3 XBL 校准为 **`series=1`（Rate-A）**，独立冷启 `boot_a` 实测 UFS HS-G5 2-lane **`882.5 MB/s` 写+fsync / `1345.7 MB/s` 读**。
- 当冷启 `boot_a` 偶发 ABL 将 UFS 回退到 PWM-G1 1-lane（`pwrmode=0x55`, `0.12 MB/s`）时，`ufs-hs=1`（默认开启，`ufs-hs=0` 首行零触碰逃生阀）自动通过安全 UFSHC + DME + GCC (`0x00100000+0x77000`，**严禁触摸 `0x01d80000` QMP PHY 避免 NoC 死锁**，零 `CLK_OFF` 轮询) 升至 Rate-A HS-G4 2-lane，非 `PWR_LOCAL` 自动降级 HS-G3 2-lane 且永不 poison `gHost`；若已为 HS（`0x11`）则在 `mapPhys` 前即返回 `AlreadyHs` 零硬件写。

### 4. `com.apple.kernel __TEXT` 回收与永久 `0 SEG __NATIVE_RODATA` 门禁（`preflight_audit.py`, `BabylonSensors.cpp`, `BabylonUvcProto.h`）
- **实机重大踩坑沉淀**：RC7 早期曾因 `com.apple.kernel __TEXT` 超过 `__PRELINK_TEXT` 固定空洞 `0x1db000` 仅 `1,080 B`，触发 `XnuPrelink` `place_text_split()` 拆出第 12 个根段 `SEG __NATIVE_RODATA`（XNU `arm_vm_prot_init` 与 `getsectbynamefromheader("__TEXT", ...)` 均不支持），导致 `DarwinBoot` 跳转 XNU 瞬间白苹果静默死机。
- 将 `BabylonUvcProto.h`、`BabylonSensors.cpp`/`Proto.h`、`BabylonCamera.cpp` 与 `NativeUfs.cpp` 中的常量表与格式串迁入 `__DATA_CONST,__const`，回收 **`2,896 B`**（`__TEXT = 0x1da8e8 / 0x1db000`，**`+1,816 B` 裕量**，恢复 11 根段 / `hmac_off=0x372216`），并在 `scripts/preflight_audit.py` Gate A 新增永久强制拦截规则：一旦检测到 `SEG __NATIVE_RODATA` 或 `__TEXT > 0x1db000` 直接失败。

### 5. `BabylonTouchControl` 清理与 Gate C 15/15 门禁
- 移除 `tools/BabylonTouchControl/OPDUnlockSettingsView.swift` 中的系统管理员弹窗指纹授权开关与对应文案，聚焦稳定的终端 `sudo` 与锁屏侧边指纹解锁。
- Gate C 新增 `tests/babylon_uvc_host_test.cpp`、`tests/babylon_ufs_hs_host_test.cpp`（及 `ShengUfs/tests/HsPowerMode.cpp`）并扩展 `tests/babylon_camera_host_test.cpp`（48 组合 4 线程并行 vs 单线程 bit-exact 校验），`preflight_audit.py --no-cache` 全量 Gate A/C（**15/15 PASS**）/D 绿灯通过。

---

## 十二、RC8：USB-C OTG 外设实机打通、原生 60/120Hz 双档切频、小米 67W Mi-PPS 认证与解锁黑屏双层加固（`boot_a` 正式落盘）

- **正式落盘双系统镜像**：`scratch/boot-dualboot-babylon-315g-rc8.img`（`121,401,344 B` = `115.78 MiB <= 192 MiB`，SHA-256 `a9adfd3c49dd98c7e87bace40c9e54a2247132becb0c6642e64b5f3a8c9ee824`，内嵌已打 10/10 XHCI 补丁并封签的 `kernel.macho` `b5d9a284...`，11 根段 / 0 `SEG __NATIVE_RODATA` / `__TEXT = 0x1da850 / 0x1db000` 余量 `+1,968 B` / `hmac_off=0x37217d`，复用静音 UEFI FD `a03bc336...`、`gpuaddon` `2fcc4d8e...`、`trustcache` `e5b803be...`）。

### 1. USB-C OTG Host 彻底打通（实机外接 USB 键盘正常识别与打字）
- **根因 1（平台电源树断层，`UniXNU/drivers/ArmDTPlatform/ArmDTPlatform.cpp`）**：`ArmDTPlatform` 漏覆写 `PMRegisterDevice(IOService *theNub, IOService *theDevice)`，继承 XNU 兜底把 `IOUSBHostDevice` 直接挂到 `IOPMrootDomain` 而非 `AppleUSB20XHCIPort`，导致 `AppleUSB20XHCIPort` 枚举刚过 `186 ms` 即因无 power child 主动切入 `kPowerStateSuspended (PORTSC.PLS=3 U3)`，造成 `GET_DESCRIPTOR` 5s 超时与 `STOP_ENDPOINT` 卡死循环。现 1:1 对齐苹果原生 `AppleARMPE::PMRegisterDevice` 沿 `getProvider()` 上溯挂入首个 `gIOPowerPlane` 父节点（含自环防护，现有显示/背光/电池/Virtual UVC 全零回归）。
- **根因 2（`QcomDwc3` Host 角色隔离与 SM8550 19.2 MHz 寄存器 + 10 处 XHCI Interrupter 0 补丁）**：
  - `QcomDwc3.cpp`：`hostStats()` 仅统计 `QcomDwc3Xhci (gHost)` 子树下活跃非虚拟外设（修复空口误报 Virtual UVC 为 `conn=1`）；`leaveRole(kRoleHost)` 清零 `gCoreRole = kRoleNone` 确保每次 `otg=0→1` 必执行完整 `GCC_USB30_PRIM_BCR` + eUSB2 PHY/repeater + `powerOffAllRoothubPorts()` 复位；`gXhciRegs` 映射扩至 `0x8000` 补齐运行态诊断；
  - `QcomEusb2Phy.h`：补入 MIX Fold 3 DTS 实机 PM8550B Host/Device 7 项调优表、`PLL_CPBIAS_CNTRL`、`GCTL/GUCTL/GFLADJ (含 REFCLK_LPM_SEL bit 23)/GUCTL1` 与 `UsbHostControllerUSB2LPMPolicy=false`；
  - `scripts/patch_xhci_interrupter0.py`：对 `AppleUSBXHCI` 10 处 Transfer TRB 定向 `Interrupter 1/2 -> 0` 并支持 `--verify` 10/10 复验；新增 `tests/babylon_dwc3_otg_host_test.cpp`。

### 2. 原生 `60Hz / 120Hz` 双档刷新率热切（`WindowServer` / 系统设置 / FPS 工具全链路同步）
- **根因**：此前仅在开机 `vsync=120 vsync-fixed=1` 下发布单档 `TimingElement`（`1000`），运行时改 `kern.unixnu_vsync_hz=60` 不会通知 `WindowServer` 重读 `IOMFBDisplayRefresh`，且 `gopDirectPipeline=1` 在 `flipStagedNow()`/`tryStageNext()` 路径绕过了 `swapPaceDeadline` 节流。
- **修复**：
  - `UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp` & `NativeVsyncPolicy.h`：内外屏对称发布 `120 Hz (id=1000, score=2000)` 与 `60 Hz (id=1002, score=1000)` 双档 `IOAVTimingElement`；`setDigitalOutMode()` 经 `setVsyncHz()` WorkLoop 串行化同步刷新 `DPTimingModeId` 与 `gRuntimeVsyncHz`（零 DSI 重置、零闪烁）；封堵 `gopDirectPipeline` 绕过节流并引入 `interval >> 3`（12.5%）防抖容差、修复 `vsyncTick()` 对外屏 `paceDeferred` 的清零竞态；
  - `tools/BabylonTouchControl/OPDTelemetryBridge.mm`：`setVsyncHz:` 优先走 `CGDisplayCopyAllDisplayModes` + `CGDisplaySetDisplayMode(..., kCGConfigureForSession)`（零污染 `displays.plist`），实机确认 `CUR=958x1080@60` 全分辨率暴露 `@60 / @120`。

### 3. 小米 67W Mi-PPS 超级快充认证补齐（含第三方多协议 67W 充电头）
- **根因**：第三方多协议 67W 充电头拒绝 `UCSI SET_UOR`（`DR_SWAP` 返回 `-95`）但 ADSP 已暴露 `SVID=0x2717 / id=0xa819 / watts=67`；同时 `ShengChargeAuth.c` 缺少 `xiaomi-mipps-auth` 在 `VdmState == 4/5` 命中后的 `500 ms` 稳态间隔，导致第 5 步 `Set 0x11` 挑战码超时。
- **修复**：`package/ShengChargeAuth.c` & `package/tests/charge_auth_host.c` 在 `ChargeHostRole` 失败/超时时降级直接探查 `0x17 (SVID)`，在 `vdm_next()` 对 `vdm_command=4/5` 补齐 `500 ms` post-match settle 并将 VDM 超时放宽至 `3000 ms`，超时时通过 `0x12=0 -> 0x13=0 -> 0x18=0` 安全收口保护电荷泵并回显 `VdmState`。实机第三方 67W 充电头验证通过：**`result=0, adapter=1, fast=1, fg_fast=1, auth=0x1f07, icl=6000mA, fcc=9870mA, AdapterDetails=67W`**。

### 4. 解锁后偶发黑屏三层根治（`WindowServer` 息屏遮罩跨会话竞态 + 锁屏插件 + 内核背光）
- **根因 1（实机现场抓获，`WindowServer` `window 0x190` `layer=2147483646` 永久泄漏）**：屏幕休眠瞬间 `WindowServer` 会在桌面会话上屏息屏纯黑遮罩 `0x190`（仅硬件鼠标在更上层可见，且尺寸为内屏 `958×1080`，切外屏时恰好盖住顶部 3/4 露出底部 1/4）；随后 4 秒 `com.apple.screenIsLocked`（`.deliverImmediately`）触发 `BabylonTouchControl` 在**屏幕仍休眠时**调用 `SACSwitchToLoginWindow()` 强行切去登录会话，导致 `WindowServer` 丢失对原会话 `0x190` 的跟踪而永久滞留黑幕；同时后台非控制台会话期间 `OPDTelemetryBridge.mm` 误触发了 `self-heal` 显示配置事务。
- **根因 2（锁屏插件与内核背光竞态）**：`BabylonUnlockMechanism.mm` 锁屏解锁路径未主动销毁黑窗，且 `AppleARMBacklight.cpp` / `LegacyDisplayProbe.cpp` 存在 DSI CMD DMA 并发与唤醒竞态。
- **三层完整修复**：
  - **`BabylonTouchControl`（`OPDUnlockSettingsView.swift`、`OPDLiquidGlassUI.swift`、`OPDTelemetryBridge.mm`）**：监听 `screensDidSleep`/`screensDidWake` 并检查 `CGDisplayIsAsleep()`，息屏期间严禁调用 `SACSwitchToLoginWindow()`（仅记 `pendingSwitchOnWake`，等屏幕唤醒且 `WindowServer` 撤清 `0x190` 后延时 `350 ms` 二次核验仍锁屏再切换，亮屏手动锁屏保持 0 延迟）；`syncWindowServerForKernelDisplayMode()` 入口增加 `kCGSessionOnConsoleKey` 门禁禁止非控制台会话触碰显示配置；
  - **锁屏插件（`tools/BabylonUnlock/Plugin/BabylonUnlockMechanism.mm`）**：引入引用计数 `BabylonWindowHolder`，解锁 `SetResult(Allow)` 后 `250 ms` 主线程强制幂等 `orderOut:` + `close`（零 UAF），销毁前持续响应内外屏尺寸切换；
  - **内核态（`package/AppleARMBacklight.cpp`、`package/LegacyDisplayProbe.cpp`）**：新增 DSI0/DSI1 CMD DMA 共享叶锁 `babylon_dsi_cmd_lock` + `sendOledDcs51To` 3× 重试、内屏 `gInnerDarkened` 每帧自愈、`sheng_backlight_display(false)` 必清 `gWaking`、`babylon_set_active_display(0)` 同步恢复 Clamshell 并区分 `gZeroFromClamshell` 防过时 `DBV=0` 写黑内屏。
- **门禁与功耗验证**：`preflight_audit.py --no-cache` 全量 Gate A/C（**16/16 PASS**）/D 绿灯；5 分钟静置监控实测 CPU 静置 **`8.2%–8.4%`**、GPU **`0% (L1)`**、SoC **`44.9°C`**、可用内存余量 **`86%`**、功耗 **`~3.36W`**。

---

## 十三、RC9：合盖电池深睡电源键唤醒四层全链路根治（`boot_a` 正式落盘）

- **正式落盘双系统镜像**：`scratch/boot-dualboot-babylon-315g-rc9.img`（`121,401,344 B` = `115.78 MiB <= 192 MiB`，SHA-256 `75a28a3e0aabf6b99e7c2b06cc647c6bfcd91e9b30c314cd61534bc96ca56ac3`，内嵌已打 10/10 XHCI 补丁并封签的 `kernel.macho` `e3694fc8...` 11 根段 / 0 `SEG __NATIVE_RODATA` / `hmac_off=0x37217d`，`kernel.macho.adt` `a61b467f...` 携带 7 条 `/chosen/text-fixups`，复用静音 UEFI FD `a03bc336...`、`gpuaddon` `2fcc4d8e...`、`trustcache` `e5b803be...`）。

### 合盖态电源键无法唤醒四层根因与修复
1. **XNU `IOPMrootDomain` DarkWake 入口漏判 `clamshellSleepDisableMask`（`patches/xnu-12377/sheng-platform-sleep.patch`）**：
   - `IOPMrootDomain.cpp` 其余三处（`shouldSleepOnClamshellClosed` / `shouldSleepOnRTCAlarmWake` / `checkSystemCanSustainFullWake`）均已检查 `!clamshellSleepDisableMask`，唯独 `evaluatePolicy()` DarkWake 入口（L9336）仅判 `clamshellClosed && !(desktopMode && acAdaptorConnected)`，导致合盖深睡按电源键唤醒进入 DarkWake 时即刻被 `privateSleepSystem(Maintenance)` 打回睡眠。
   - 补齐 `!clamshellSleepDisableMask` 判据后，合盖深睡唤醒保持在线不回睡。
2. **内核态直通 FullWake 提权（`package/ShengSleep.cpp`, `package/ButtonProbe.cpp`）**：
   - 平台深睡唤醒后在调用 `requestUserActive()`（异步通知 `powerd`）的同时，显式调用 `IOPMrootDomain::reportUserInput()`（`__ZN14IOPMrootDomain15reportUserInputEv`），直接于内核态提交 `kStimulusDarkWakeActivityTickle` 立即提权 FullWake。
3. **息屏未深睡时绕过合盖 `Built-In` HID 屏蔽（`package/ButtonProbe.cpp`）**：
   - 屏幕已灭（`native_legacy_panel_off != 0`）但 CPU 尚未进入平台睡眠时，此前仍按 420 ms 走 `Built-In=true` HID 上报 `kReportPower`（合盖下被 macOS 丢弃且 420 ms 为休眠手势）；现改为在上升沿直接触发 `babylon_ulps_wake_active()` + `reportUserInput()` + `requestUserActive()` 并吞掉本次按键与释放。
4. **用户态 `powerd` 电池态 Clamshell 拒绝点亮外屏（`board.toml` `text_fixups` + `kernel.macho.adt`）**：
   - 实机 `log show` 捕获 `powerd` 在纯电池合盖深睡唤醒时输出 `DesktopMode check on Battery 0` → `In a darkwake state and cannot sustain full wake`，拒绝向 `WindowServer` 下发 `requestDisplayState: state 2`。
   - 反汇编 `powerd`（`26C5035r` fat）精确定位两处指令，并在 `board.toml` `/chosen/text-fixups` 新增 2 条 4 字节签名页校验后热补丁（零改动系统分区）：
     - `powerd,122164,80000034,1f2003d5`（`isDesktopModeActive` `cbz w0 -> nop`，电池态同样放行外屏 `DesktopMode`）；
     - `powerd,121c40,c0010036,c0010034`（`canSustainFullWake` `tbz w0, #0 -> cbz w0`，接受 `EvaluateClamshell` 写入的 `DesktopMode` 标志位 `0x10`）。
- **实机验证**：纯电池合盖进入平台深睡（Wi-Fi 离线 ping 不通）后，保持合盖短按电源键外屏立刻正常点亮并恢复触控（`text-fixup: powerd+0x122164 / +0x121c40 applied`、`Total Sleep/Wakes: 1`）。
