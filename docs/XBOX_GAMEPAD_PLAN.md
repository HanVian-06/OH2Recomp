# OH2Recomp Xbox 手柄支持方案

> 状态：**方案阶段，未修改任何实现代码，未提交，未 PR**
> 日期：2026-12-23
> 目标设备：vivo PA2373 / DPD2221（Mali-G710，Android，adb `400D9L01EM00000`）
> 目标 IPA：`100.87173.221121`（资源目录 `ipa_inspect/ab_10087173/OH2`）

## 0. PR 纪律（强制）

**没有改完之前不要 PR，用户明确说「PR」时才 PR。**

- 本方案文档仅作为本地工作文档，**不 commit、不 push、不创建 Pull Request**。
- 实现阶段只允许本地修改、本地编译、root 静默安装到平板验证；**不得执行 `git commit`、`git push`、`gh pr create` 或任何 PR 相关动作**，直到用户明确发出「PR」指令。
- 手柄实现建议单独分支，与已完成的 Mali-G710 / 多版 IPA 修复（`8e69ff4`）分开，避免污染已验证通过的提交。
- 当前工作区存在未提交改动（`CONTRIBUTING.md`、`README.md`、`UiStrings.java`、`scripts/m5/l10n_zh.json`、`src/metal_vk/mtl_vk_diag.*` 等），开始实现前需先确认是否隔离，禁止把无关改动混入手柄提交。

---

## 1. 结论

Xbox 手柄不可用**不是渲染、不是 IPA、不是着色器问题**，而是输入链路在移植层完全断开：

1. OH2 的 iOS 原版基于 UE4 `IOSController`，通过 Apple `GameController.framework` 的 `GCController` / `GCExtendedGamepad` 读取手柄。
2. 当前移植把 `GCController` 做成了返回空数组的空桩，`[GCController controllers]` 恒为空，游戏永远认为「没有手柄」。
3. Android 侧 `touch_bridge` 不区分输入来源：手柄摇杆运动事件被误转成 `UITouch`，Xbox B 键对应的 `AKEYCODE_BACK` 被全局吞掉。

修复方式：新增「Android 手柄事件采集 → Objective-C GameController 对象树仿真」两层桥接，**完全不触碰 Metal/Vulkan 渲染与已验证的 Mali 修复**。

---

## 2. 事实证据（静态核查，已验证）

### 2.1 游戏本体确实使用 GameController.framework

对 `ipa_inspect/ab_10087173/OH2`（54,689,053 bytes）的字符串/导入符号扫描：

- Framework 路径：`/System/Library/Frameworks/GameController.framework/GameController`
- 导入符号：`_OBJC_CLASS_$_GCController`、`_GCControllerDidConnectNotification`、`_GCControllerDidDisconnectNotification`
- 偏移 `44027315` 附近为连续的 UE4 IOSController 选择器块：

```text
startWirelessControllerDiscoveryWithCompletionHandler:
valueForKey:
intValue
extendedGamepad
vendorName
setPlayerIndex:
setControllerPausedHandler:
playerIndex
controllers
motion
buttonA
isPressed
buttonB
buttonX
buttonY
leftShoulder
rightShoulder
leftTrigger
rightTrigger
dpad
up
down
right
left
leftThumbstick
xAxis
yAxis
rightThumbstick
```

- UE4 键名：`Gamepad_LeftX`、`Gamepad_LeftY`、`Gamepad_RightX`、`Gamepad_RightY`、`Gamepad_LeftTriggerAxis`、`Gamepad_RightTriggerAxis`、`Gamepad_FaceButton_Bottom/Top/Left/Right`、`Gamepad_DPad_*`、`Gamepad_LeftShoulder/RightShoulder`、`Gamepad_Special_Left/Right` 等共 32 项。
- 图标/标签：`EConsoleForGamepadLabels::XBoxOne`、`EButtonIconsMode::Xbox`、`DUALSHOCK 4 Wireless Controller`、`DualSense Wireless Controller`。
- 配置键：`bAllowControllers`、`EnableGamepadNavigationMode`、`ForcePSGamePadIcons`、`bOffsetPlayerGamepadIds`、`CaptureJoystick`。
- 符号表已就绪：`src/loader/undef_805_table.inc:29` 声明 `M(GCController, NSObject)`，`:166-167` 声明两个连接通知，**无需改 loader**。

### 2.2 空桩导致游戏看不到手柄

| 位置 | 当前行为 | 后果 |
|---|---|---|
| `src/runtime/framework_stubs.cpp:316` | `GCController.controllers` → `stub_ret_empty_arr` | 手柄列表恒空 |
| `src/runtime/framework_stubs.cpp:317` / `:274` | `startWirelessControllerDiscoveryWithCompletionHandler:` 仅空调 block | 无发现流程 |
| `src/runtime/framework_stubs.cpp:318` | `extendedGamepad` → `stub_ret_nil` | 即使有 controller 也读不到手柄状态 |
| `src/runtime/framework_stubs.cpp:319-322` | `vendorName`→nil、`playerIndex`→0、`setPlayerIndex:`/`setControllerPausedHandler:`→nil | 无法识别/分配玩家、无法响应暂停 |
| `src/runtime/framework_stubs.cpp:335-338` | `NSNotificationCenter` 四个 addObserver/removeObserver 全 no-op | 连接/断开通知永不投递 |
| `src/runtime/ns_bridges.cpp:2018` | `NSObject valueForKey:` → `m5_ns_ret_nil` | 若 UE4 用 KVC 取 GC 元素，结果为 nil |

### 2.3 Android 输入被误分流

`src/platform/touch_bridge.cpp:176-209`：

- 只处理 `AInputEvent_getType == AINPUT_EVENT_TYPE_KEY` 中的 `AKEYCODE_BACK`（`:181-187` 直接吞掉并 `return 1`），其余 key 事件 `return 0`。
- 所有 `AINPUT_EVENT_TYPE_MOTION` 不检查 `AInputEvent_getSource`，统一按 `AMotionEvent_getX/Y` 映射到 `UITouch`（`:194-209`）。
- Xbox 手柄的 `SOURCE_GAMEPAD` 运动事件会被当成坐标接近 (0,0) 的假触摸；Android 将 Xbox **B 键映射到 `AKEYCODE_BACK`**，导致 B 键被吞。

---

## 3. 分层实施方案

### 第 0 层：事实型日志（第一动作，先不改实现）

按「先建立可证伪观测、再动实现」原则，先做一个**仅加日志**的诊断版本：

- 新增可开关 tag `OH2_GAMEPAD`（默认静音，触发文件 `/sdcard/Android/data/com.oceanhorn2.port/files/.oh2_gamepad_log` 开启；验证完移除或保持静音）。
- 在 `oh2_platform_handle_input_event` 入口打印：`type`、`source`（十六进制）、`deviceId`、`keyCode`、`scanCode`、`action`，以及所有 `AMotionEvent_getAxisValue` 非零轴（axis id + value）。
- 在 `GCController` 空桩各 IMP 打印调用计数（至少 `+controllers`、`-extendedGamepad`、`-setControllerPausedHandler:`）。
- 外部取证：`adb shell dumpsys input`、`adb shell getevent -il`，在平板配对 Xbox 手柄后逐键/逐轴记录真实映射。

**要回答的假设**：
- H1：Android 已识别手柄且 `SOURCE_GAMEPAD` 事件确实到达 `android_main` 的 `onInputEvent`。
- H2：UE4 IOSController 确实周期性调用 `[GCController controllers]` 并访问 `extendedGamepad`。
- H3：右摇杆与 LT/RT 在 Android 上实际使用的 axis 编号（Z/RZ、RX/RY、LTRIGGER/RTRIGGER、GENERIC_* 需实测，禁止凭经验写死）。
- H4：`valueForKey:` / `intValue` 是否参与 GC 元素访问（必要时对 IOSController 函数做定点反汇编确认）。

### 第 1 层：Android 手柄事件采集

新增 `src/platform/gamepad_bridge.{cpp,h}`，修改 `src/platform/touch_bridge.cpp`：

1. **按 source 分流**：在 `oh2_platform_handle_input_event` 入口判断 `AInputEvent_getSource(event)`：
   - `AINPUT_SOURCE_GAMEPAD` / `AINPUT_SOURCE_JOYSTICK` / 同 `deviceId` 的 `AINPUT_SOURCE_DPAD` → `oh2_platform_gamepad_on_event(event)` 并 `return 1`，**绝不进 UITouch 路径**。
   - `AINPUT_SOURCE_TOUCHSCREEN` / `AINPUT_SOURCE_MOUSE` / 其他 → 原触摸逻辑不变。
2. **每设备状态**：按 `AInputEvent_getDeviceId` 建槽（支持 1~4 个手柄），存原子快照 `GamepadState`：
   - 14 个数字按键：`buttonA/B/X/Y`、`leftShoulder/rightShoulder`、`dpadUp/Down/Left/Right`、`leftThumbstick/rightThumbstick`按下、`pause/menu`
   - 6 个模拟量：`leftStickX/Y`、`rightStickX/Y`、`leftTrigger`、`rightTrigger`（0..1）
   - 死区：摇杆 0.15~0.20；扳机按下阈值 0.10；dpad 用 HAT 轴 ±1 并加轻微回差防抖。
3. **按键映射（待 H3 实机日志校准）**：

| Android 键码 / 轴 | GC 元素 | 备注 |
|---|---|---|
| `AKEYCODE_BUTTON_A` (96) | `buttonA` | Xbox A |
| `AKEYCODE_BUTTON_B` (97) / `AKEYCODE_BACK` (4, source=GAMEPAD) | `buttonB` | **关键**：仅手柄来源的 BACK 映射为 B；非手柄 BACK 仍吞掉防误退 |
| `AKEYCODE_BUTTON_X` (99) / `BUTTON_Y` (100) | `buttonX` / `buttonY` | |
| `AKEYCODE_BUTTON_L1` (102) / `R1` (103) | `leftShoulder` / `rightShoulder` | |
| `AKEYCODE_BUTTON_L2` (104) / `R2` (105) 或 `AXIS_LTRIGGER` (17) / `RTRIGGER` (18) | `leftTrigger` / `rightTrigger` | 优先模拟轴值，数字键作回退 |
| `AKEYCODE_DPAD_UP/DOWN/LEFT/RIGHT` (19-22) 或 `AXIS_HAT_X` (15) / `HAT_Y` (16) | `dpad.up/down/left/right` | |
| `AKEYCODE_BUTTON_THUMBL` (106) / `THUMBR` (107) | `leftThumbstick` / `rightThumbstick` 按下 | |
| `AKEYCODE_BUTTON_START` (108) / `SELECT` (109) / `MODE` (110) | `setControllerPausedHandler:` block / menu | |
| `AXIS_X` (0) / `AXIS_Y` (1) | `leftThumbstick.xAxis` / `yAxis` | |
| `AXIS_Z` (11) / `AXIS_RZ` (14) 等（待实测） | `rightThumbstick.xAxis` / `yAxis` | 依 H3 结果定 |

4. **连接/断开检测**：NativeActivity 的 `onInputEvent` 收不到设备拔出事件。通过 JNI 用 `ANativeActivity->env/clazz` 调 `android.view.InputManager.getInstance().getInputDeviceIds()` 周期轮询（约 1s），必要时取 `InputDevice.getVendorName()/getProductName()` 填 `vendorName` 与 Xbox 识别；状态变化时同步槽位并通知第 2 层。

### 第 2 层：Objective-C GameController 对象树仿真

在 `src/platform/gamepad_bridge.cpp`（或独立 `src/runtime/gc_controller_bridge.cpp`）用 `oh2_objc_ensure_class` / `oh2_objc_register_class_method` / `oh2_objc_register_instance_method` 注册，所有对象预分配并 `oh2_objc_mark_immortal`，避免 ARC 生命周期问题：

| ObjC 类 | 方法与返回 |
|---|---|
| `GCController` | `+controllers` → `oh2_objc_array_create` 当前已连接实例数组；`-extendedGamepad` → 对应 `GCExtendedGamepad`；`-vendorName` → `oh2_objc_create_string`；`-playerIndex` / `-setPlayerIndex:`；`-setControllerPausedHandler:` 保存 block 并在 Menu 键触发 `b->invoke(b, self)` |
| `GCExtendedGamepad` | `buttonA/buttonB/buttonX/buttonY`、`leftShoulder/rightShoulder`、`leftTrigger/rightTrigger`、`dpad`、`leftThumbstick/rightThumbstick` → 对应元素对象；必要时覆写 `valueForKey:` 按名称返回元素 |
| `GCControllerButtonInput` | `-value` → float 0..1；`-isPressed` → uint8 (value > 0.1)；`-isAnalog` → uint8 |
| `GCControllerAxisInput` | `-value` → float -1..1 |
| `GCControllerDirectionPad` | `-up/-down/-left/-right` → `GCControllerButtonInput`；`-xAxis/-yAxis` → `GCControllerAxisInput` |

- 替换 `framework_stubs.cpp:315-322` 的 GC 空桩为真实桥接实现（保留不动其他 framework stub）。
- 给 `NSNotificationCenter` 补真实的 `addObserver:selector:name:object:`、`removeObserver:`、`postNotificationName:object:`：按通知名匹配观察者表，在手柄连接/断开时经主线程投递 `GCControllerDidConnectNotification` / `GCControllerDidDisconnectNotification`；同时 `+controllers` 返回实时数组，兼容「轮询」与「通知」两种 UE4 路径。
- 线程模型：Android 输入线程写 `std::atomic` 快照，UE4 游戏线程读 ObjC IMP；单帧内读取一致，不加重锁。

### 第 3 层：构建接入与配置核实

- `src/platform/CMakeLists.txt`：加入 `gamepad_bridge.cpp`。
- `src/platform/platform_bridges.h`：声明 `oh2_platform_gamepad_init()` / `oh2_platform_gamepad_shutdown()` / `oh2_platform_gamepad_on_event()` / `oh2_platform_gamepad_sync_devices()`。
- `android/app/src/oh2_android_main.cpp`：`on_window_ready` 中 `oh2_platform_init()` 之后初始化手柄桥接；`APP_CMD_DESTROY` 中关闭；`APP_CMD_RESUME/GAINED_FOCUS` 时同步一次设备列表。
- **不预先改 UE4 配置**：先由第 0 层日志确认 `+controllers` 是否被周期调用；若未被调用，再排查 `bAllowControllers` / `EnableGamepadNavigationMode` 与 `ensure_android_ue4_config` 生成的 `DeviceProfiles.ini` / `Engine.ini`。

---

## 4. 验证清单（每轮只改一个变量，记账「假设→结果→回退结论」）

| 步骤 | 假设 | 需要的证据 | 判定 |
|---|---|---|---|
| 1 | H1 Android 已识别并投递手柄事件 | `dumpsys input` + `OH2_GAMEPAD` 日志；A/B 对照现网 APK vs 仅加日志 APK | 有 `SOURCE_GAMEPAD` 事件方可进入第 1 层 |
| 2 | H2 UE4 轮询 GCController | `+controllers` 调用计数、`extendedGamepad` 访问日志 | 有周期调用方可确认 ObjC 仿真路径正确 |
| 3 | H3 键码/轴映射正确 | 逐键逐轴实机日志 + 游戏内响应 | 左/右摇杆、A/B/X/Y、LB/RB、LT/RT、十字键、Menu 全部有效 |
| 4 | H4 触摸与返回键无回归 | `OH2_TOUCH` 无假触摸；点菜单/剧情对话正常；侧滑返回不退出；手柄 B 不退出游戏 | 通过 |
| 5 | H5 热插拔正常 | 蓝牙断开→重连日志与游戏内响应，无幽灵手柄 | 通过 |
| 6 | 渲染无回归 | 沿用 `scripts/gate_m5_retry.ps1` 构建、root 静默安装，重跑标题/剧情与 4609 shader 缓存验证 | 通过 |

构建与安装沿用已验证流程：
`scripts/gate_m5_retry.ps1` → `adb push <apk> /data/local/tmp/oh2_root.apk` → `su -c 'pm install -r -d /data/local/tmp/oh2_root.apk'`。

---

## 5. 风险与排查优先级

| 风险 | 说明 | 对策 |
|---|---|---|
| `AKEYCODE_BACK` 冲突 | Xbox B → Android BACK，全局吞会失效，不吞会误退 | 按 `AInputEvent_getSource` 精确区分 |
| 摇杆被当触摸 | 现网所有 MOTION 无条件转 UITouch | 入口先按 source 分流并 `return 1` |
| 右摇杆 / LT / RT 轴号因手柄固件而异 | 不同 Xbox 手柄/Android 版本映射不同 | 第 0 层实机取证后再写死，异常设备留可配置回退 |
| `valueForKey:` 返 nil | `ns_bridges.cpp:2018` 当前恒 nil | 第 0 层确认是否参与 GC 访问；参与则在 `GCExtendedGamepad` 上覆写 |
| 通知中心全 no-op | 只让 `+controllers` 返非空可能导致连接事件丢失 | 同步补真实观察者表与通知投递 |
| 拔出无系统事件 | 残留幽灵手柄导致摇杆漂移 | JNI 轮询 `InputManager.getInputDeviceIds()` |
| 工作区未提交改动混杂 | l10n / diag 文件未提交 | 手柄改动独立分支，实现前隔离 |

---

## 6. 改动文件清单（预计，方案阶段均未修改）

- 新增：`src/platform/gamepad_bridge.cpp`、`src/platform/gamepad_bridge.h`
- 修改：`src/platform/touch_bridge.cpp`、`src/platform/platform_bridges.h`、`src/platform/CMakeLists.txt`
- 修改：`src/runtime/framework_stubs.cpp`（GC 空桩替换）、`src/runtime/ns_bridges.cpp`（通知中心）
- 修改：`android/app/src/oh2_android_main.cpp`（初始化/关闭/设备同步）
- 可选：`README.md`（手柄支持与按键映射说明）

> **再次强调：以上全部需等用户明确说「PR」才允许 commit / push / 创建 PR；在此之前只做本地修改与本地验证。**

---

## 7. 实现结果与实机验证记录（2026-12-23，尚未 commit）

### 已落地改动

- 新增 `src/platform/gamepad_bridge.cpp` / `gamepad_bridge.h`：
  - `GCController` / `GCExtendedGamepad` / `GCControllerButtonInput` / `GCControllerAxisInput` / `GCControllerDirectionPad` 真实桩对象；`NSNotificationCenter` 真实观察者表与通知投递。
  - Android 输入按 `AInputEvent_getSource` 分流：手柄/摇杆事件不再落入触摸路径；B 键（`AKEYCODE_BACK`）只作手柄 B，不退出游戏；Menu/Start/Mode 触发 `paused_handler`。
  - 轴布局探测（`rx_active` / `z_negative_seen` / `lt_axis_seen` / `rt_axis_seen`）兼容 RX/RY 与 Z/RZ 两种右摇杆上报、LTRIGGER/BRAKE 与 GAS 两种扳机上报；死区 0.18。
  - JNI 侧在 native_app_glue 线程自取/附着 `JNIEnv`（修复启动 SIGABRT），并每 400ms 轮询 `InputManager` 做热插拔。
- 修改 `src/platform/touch_bridge.cpp`、`platform_bridges.h`、`CMakeLists.txt`、`audio_bridge.cpp`、`android/app/src/oh2_android_main.cpp`（主循环改 `ALooper_pollOnce(250)` 并驱动轮询）、`src/runtime/framework_stubs.cpp`（移除旧 GC 空桩）。
- 诊断开关：`<bundle_root>/.oh2_gamepad_log` 存在时启用 `OH2_GAMEPAD` tag 日志，否则静音。

### 实机缺陷与根因（「A / 视角键像长按，松开不松开；X 正常」）

- 事实证据：反汇编 UE4 `FAppleControllerInterface`（`build/m5/ctrl_func.asm`）确认每帧循环末尾调用 `[extendedGamepad saveSnapshot]` 并把返回值作为上一帧状态，下一帧对比元素值变化（含回中阈值 ≈0.24）后分发；首版桥接未实现 `saveSnapshot`（返回 nil），导致松开/回中（live 值变为 0）无法被判定为变化，而连续按住的 X 仍能触发。
- 修复：为每槽增加冻结快照状态 `g_snaps[slot].state` 与独立快照对象树 `g_snaps[slot].gamepad_obj`（元素对象通过 `src` 指针区分读实时槽或快照槽）；实现并注册 `-[GCExtendedGamepad saveSnapshot]`，把当前实时 `SlotState`（`key_mask` / `raw_axis` / 轴探测标志等）整体拷贝进快照并返回快照对象。

### 实机验证（vivo PA2373 / Android 15 / Mali-G710，KernelSU root 安装，uinput 虚拟 Xbox 手柄注入输入）

| 用例 | 注入 | 结果 |
|---|---|---|
| 左摇杆短推后松开 | `abs 1 0` 900ms → `abs 1 32767` | 松手后角色停下不再继续跑；前后 1.5s 截图 `m2/m3` 仅环境动画差异，日志 `POLL ax elem=1 v=1.00 → -0.00`、`SNAP mask` 正常翻转 |
| 右摇杆视角 | `abs 2` 负值激活 Z 识别 → 右推 700ms → 回中 | 视角只在按住时转动，松手即停；`R(1.00,0.00) → R(0.00,0.00)` |
| A 短按 | `key 304` 120ms | `POLL btn elem=0 v=1.00→0.00`，`SNAP mask=0x1→0x0`，角色不卡在滚动/交互状态 |
| X 短按 | `key 308` 90ms | 单次挥剑后回到待机，`mask=0x8→0x0` |
| RB 短按 | `key 311` 90ms ×2 | 第一次打开道具菜单、第二次关闭，无连续重开 |
| LT 扳机 | `abs 10 1023` 2.5s → 0 | 按住进入瞄准（HUD 变 `RT 射击`），松开后退出瞄准并恢复原 HUD |
| 十字键 | `abs 16` HAT0X 350ms → 0 | `POLL btn elem=11 v=1.00→0.00`，`mask` 恢复正常 |
| 稳定性 | 连续游玩 10 分钟以上 | 进程存活、`logcat -b crash` 为空 |

> 备注：该存档在读档后约数十秒会触发「巨蟹怪」伏击战，战斗中的镜头自动跟随会造成截图差异，属游戏逻辑而非输入粘滞；判读时以 `OH2_GAMEPAD` 的 `SNAP/POLL/AXIS/KEY` 值为准。
