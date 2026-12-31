# Mi Pad 2 硬件回归测试

本目录用于当前 Mi Pad 2 内核的真机回归，不是通用 Linux 硬件诊断工具。

## 辅助包源码与干净构建回归

```bash
python3 fix_file/tests/mipad2-package-source-test.py
```

无需平板或 makepkg。测试仅从各 PKGBUILD 声明的本地源文件构建临时
`srcdir`，核验 SHA-256，再隔离执行 `package()` 检查实际文件安装；
不执行被打包的辅助脚本，不安装包或改变服务。
用于防止依赖仓库中预填充的 `src/`，导致 `makepkg -C` 清掉真实源文件。
实际源码包生成和从源码包重新干净构建仍需 Arch/CachyOS 验证。

USB 串口交接 guard 的离线回归：

```bash
python3 fix_file/tests/mipad2-usb-serial-handoff-test.py
```

抽取实际 helper 的只读绑定检查函数，在临时普通文件上验证 ACM／UDC／
VID/PID 与链接，防止 switch_root 或重复启动时无故 rebind。
模拟“无主机”文件只验证 guard 不依赖连接状态，不能代替真机拔线启动测试。

## 原子运算有意回绕回归

```bash
python3 fix_file/tests/mipad2-atomic-wrap-test.py --cc gcc
python3 fix_file/tests/mipad2-atomic-wrap-test.py --cc clang-21
```

测试抽取实际 x86 add-return 与生成的 32/64 位条件加减函数，并校验生成文件
与 generator 一致；仅用用户空间原子操作替代内核底层 read/CAS/xadd。
覆盖边界、unless guard、四线程更新、实际 IPv4 ID 表达式与独立 sanitizer 对照。
Clang21 下，无关的有符号溢出和数组越界仍应报告；GCC 的内核回绕参数会取消
有符号溢出诊断，但数组越界对照仍须报告。该测试不替代真实内核头文件构建、
内存顺序验证或新内核实机启动。没有使用 `no_sanitize` 或全局关闭检查。

`atomic-wrap-module/` 是只操作局部计数器的可选内核测试模块，不安装为默认
驱动，也不由 CI 加载。用匹配运行内核的完整构建树编译并签名后，才可临时
加载；1000 轮真实 32/64 位边界与 guard 测试结束后卸载。外部模块会增加
out-of-tree taint；这不是新内核启动验收，也不证明旧内核其他调用点已更新。

## 6.14 音频回调与原厂 DSP 回归

以下离线测试不会访问硬件、修改音量或播放声音：

```bash
python3 fix_file/tests/mipad2-rt5659-rebind-test.py
python3 fix_file/tests/mipad2-tfa-format-test.py
python3 fix_file/tests/mipad2-tfa-start-test.py
python3 fix_file/tests/mipad2-tfa-mute-worker-test.py
python3 fix_file/tests/mipad2-tfa-dsp-log-check-test.py
python3 fix_file/tests/mipad2-tfa-dsp-source-test.py
```

真实 RT5659/TFA 回调测试会抽取当前源码编译为 mock harness，验证重绑定、
暖启动、参数和故障路径；日志测试防止历史成功或仅一颗功放成功被误判。
这些测试不替代真机时钟、保护配置和听音验证。

`mipad2_tfa_dsp_test.py CANDIDATE.ko` 使用指定的环境变量
`MIPAD2_HOST`、`MIPAD2_USER`、`MIPAD2_PASSWORD` 连接测试设备。
测试默认 `MIPAD2_TFA_TEST_MODE=silent`：两次 6 秒全零 PCM、不提升音量，
检查左右两颗功放的本轮初始化与实际 DSP/时钟寄存器；每次结束后等待
7 秒，检查正常桌面 idle 下 PCM 关闭、功放断电，再恢复通用驱动。
候选 `.ko` 必须与 remote 脚本固定 SHA-256 一致，且 vermagic 匹配。

静音模式可另设 `MIPAD2_TFA_TEST_STOP_CONTROL=1`：第一段全零 PCM
仍在 RUNNING 时分别设置 `left Stop` / `right Stop`，检查真实断电和
monitor=0，再解除 Stop 检查两颗功放恢复 DSP 输入/时钟及 monitor=1。
离线真实回调另检查显式 Stop 后的 C2C unmute 能重新启用监控。
这不代替 profile/volume 控件与并发压力验证。

需要听音时显式使用 `MIPAD2_TFA_TEST_MODE=audible`。先告知听音人员；
脚本播放两次 2 秒短音，暂时将音量设为 80%，退出后恢复原值。
只有人工确认实际声音，才能记录 acoustic PASS；不能用初始化日志代替。

完整原厂 DSP 验收仍需：听音、左右声道、profile/volume、持续播放、
休眠恢复和启动持久性。未完成时保持通用 TFA989x 为默认驱动。

## `mipad2-hardware-smoke.sh`

默认模式是 **只读 smoke test**。当前脚本实际检查的范围已经远大于早期文档所写的“摄像头、电池和 UDC”，包括：

- `/boot` 是否已挂载；
- Wi-Fi interface；
- 板载 Bluetooth HCI：ACPI BCM2E9C + hci_uart_bcm，USB 蓝牙适配器不能替代；
- ALSA 声卡；
- LCD backlight；
- 触摸输入（包括 `FTSC1000:00`）；
- i915 DRM card / render node；
- `mipad2:rgb:indicator` 与 `mipad2:white:touch-buttons-backlight` LED；
- 可选的 `/dev/ttyGS0` USB serial gadget；
- `/dev/media*` 与 `/dev/video*`；
- Battery power-supply；
- BQ25890 charger 对应的 USB/Mains power-supply；
- `als`、`accel_3d`、`gyro_3d`、`magn_3d`、`incli_3d`、`dev_rotation` IIO 设备；
- 实际 UDC；
- T4KA3、OV5693 和 DW9761/DW9719 的 V4L2 子设备节点。

运行：

```bash
sudo sh fix_file/tests/mipad2-hardware-smoke.sh
```

输出含义：

- `OK`：脚本找到了当前预期的设备/接口；
- `INFO`：可选功能当前没有连接或脚本无法可靠识别，不直接判失败；
- `MISS`：当前预期的硬件接口缺失，脚本最终返回非 0。

“脚本找到设备”只表示枚举/接口层符合当前预期，不等于功能已经完成长时间稳定性验证。例如 ALSA 声卡存在并不能代替实际扬声器/麦克风测试，IIO 设备存在也不能代替传感器数据方向/精度测试。

### 摄像头枚举、实时查询与主动测试

默认（包括启动时的 systemd 审计）只看 camera sysfs 和字符设备是否存在，
不打开相机节点、不调用 media-ctl 或 v4l2-ctl。打开 DW9761/DW9719
子设备本身会通过驱动唤醒对焦马达，不能把列出控件等同于被动枚举。
默认的设备存在结果不代表对焦、旋转元数据或画面已验证。

实时检查会核对 DW9761/DW9719 对焦控件、后置 T4KA3（Back，270°）和前置
OV5693（Front，0°）的方向与旋转元数据，并确认媒体拓扑中的两个实体各自
指向对应的子设备节点。不依赖固定的 I²C 总线号或子设备编号，不采集画面：

~~~bash
sudo MIPAD2_QUERY_CAMERA_CONTROLS=1 \
    sh fix_file/tests/mipad2-hardware-smoke.sh
~~~

`mipad2-hardware-smoke.sh` 默认不会开始摄像头采集。只有显式设置：

```bash
sudo MIPAD2_ACTIVE_CAMERA_TEST=1 \
    sh fix_file/tests/mipad2-hardware-smoke.sh
```

脚本才会在上述控制查询之外，对 AtomISP video node 的 input 0/1 做主动 stream 测试。样本只写入权限 0700 的独立临时目录，退出时移除。

这一步可能触发当前仍在开发中的 AtomISP 问题，因此不建议把该环境变量长期写进自动开机任务。

## `mipad2-camera-test.sh`

```bash
sudo sh fix_file/tests/mipad2-camera-test.sh [front|rear|both]
```

脚本会动态发现 AtomISP 的视频节点，并用同一次 `v4l2-ctl` 打开过程完成格式设置和采集。当前 AtomISP 路径中，格式设置与 stream 分成两次独立打开可能导致节点恢复到传感器默认尺寸，从而触发错误或固件 pipeline 选择问题。

默认测试 1280×720 `YU12`。可用 `MIPAD2_CAMERA_PIXEL_FORMAT=NV12` 或 `YUYV` 覆盖格式，例如：

```bash
sudo MIPAD2_CAMERA_PIXEL_FORMAT=NV12 sh fix_file/tests/mipad2-camera-test.sh both
sudo MIPAD2_CAMERA_SWITCH_CYCLES=6 sh fix_file/tests/mipad2-camera-test.sh both
```

脚本会检查本次采集期间是否新增 AtomISP CSS 队列错误，并在退出时恢复运行前选中的摄像头 input；如无权限读取 `dmesg`，仍会验证采集命令与非空帧，但跳过内核日志判定。

建议先单独测试一个方向：

```bash
sudo sh fix_file/tests/mipad2-camera-test.sh rear
sudo sh fix_file/tests/mipad2-camera-test.sh front
```

单次采集有超时保护，但如果驱动进入不可中断状态，用户空间 timeout 不能保证恢复内核状态；遇到持续卡住时应重启后再继续测试。

## OV5693 前摄 OTP 校准

Host parser 回归（无需平板/摄像头）：运行
python3 fix_file/tests/mipad2-ov5693-otp-parser-test.py

fixture 从内核源抽取实际解析函数，逐值检查 module/AWB 分组与回退布局，并验证 CRC 正向及损坏 CRC 反向。


读取 416-byte raw OTP，并检查 Android 格式解析后的 320-byte 校准 NVMEM（CRC16/IBM 与固定 AF block）：

```bash
sudo sh fix_file/tests/mipad2-ov5693-otp-test.sh
```

此项验证设备 OTP 的结构与校验，不替代目视图像、色彩/白平衡和 AtomISP 实际消费校准数据的验收。

## `mipad2-camera-select.sh`

普通 V4L2 应用如果需要先选择当前输入，可使用：

```bash
sudo sh fix_file/tests/mipad2-camera-select.sh rear
```

或：

```bash
sudo sh fix_file/tests/mipad2-camera-select.sh front
```

该脚本用于选择输入，不代表目标应用一定兼容 AtomISP 的媒体拓扑或格式协商方式。

## 传感器方向矩阵

`mipad2-sensor-orientation-audit.sh` 检查 Xiaomi/Mipad2 DMI 限定下，Mi Pad 2 `8086:0001` 原始三轴传感器 hub 和 Windows 备份识别的 `8086:0002` ISS hub，为加速度计/重力、陀螺仪和磁力计导出 Android HAL 对应的 `diag(-1, 1, -1)` IIO `mount_matrix`；同时检查 rotation-from-north HID 单位指数映射。硬件 smoke test 验证实际 sysfs 矩阵值和 compass rotation scale。

这只验证方向元数据和接口，不替代真机方向响应测试。安装 `iio-sensor-proxy` 后运行 `monitor-sensor --accel`，正面朝向用户依次旋转到竖屏、左右横屏和倒置竖屏；再于冷启动和 suspend/resume 后重复。记录四个朝向，确认没有 90°/180° 偏差或频繁抖动。

## 防息屏前置

运行 Wi-Fi、USB gadget/串口、相机等硬件回归前，先关闭自动息屏并回读状态：

sudo mp2-test-no-idle enable
sudo mp2-test-no-idle status

status 只有在 inhibitor 为 active 且 idle-delay=0、idle-dim=false、AC/电池 sleep policy 均为 nothing 时才返回 0 并打印 PASS；否则返回非零，不要继续硬件测试。全部测试结束后用 sudo mp2-test-no-idle disable 恢复此前电源设置。

## 推荐回归顺序

建议至少在以下场景运行 smoke test：

1. 冷启动后；
2. suspend/resume 后；
3. 摄像头使用后；
4. 耳机插拔/音频测试后；
5. USB gadget/串口启停后；
6. 修改 ACPI、电源、I2C、媒体、HID、无线或 defconfig 后。

基础检查：

```bash
sudo sh fix_file/tests/mipad2-hardware-smoke.sh
```

相机相关改动再额外执行：

```bash
sudo sh fix_file/tests/mipad2-camera-test.sh rear
sudo sh fix_file/tests/mipad2-camera-test.sh front
```

发生问题时建议一起保存：

```bash
uname -a
dmesg > /tmp/mipad2-dmesg.txt
sudo sh fix_file/tests/mipad2-hardware-smoke.sh | tee /tmp/mipad2-smoke.txt
media-ctl -p > /tmp/mipad2-media.txt 2>&1
v4l2-ctl --list-devices > /tmp/mipad2-v4l2.txt 2>&1
```

脚本本身不会修改 BIOS、I2C 寄存器、音频 mixer 或系统电源策略；但显式开启主动摄像头测试或运行 `mipad2-camera-test.sh` 会实际启动摄像头硬件和 AtomISP pipeline。

## T4KA3 后摄 OTP / Android 标定布局

`mipad2-t4ka3-otp-calibrated-test.py` 校验 578-byte raw OTP 四组校验和，并逐字节比对 544-byte AtomISP 格式与 Xiaomi Android `dw9761_otp_format()` 布局（含 AF、LSC、AWB、CRC16/IBM）。新内核启动后运行：

```bash
sudo python3 fix_file/tests/mipad2-t4ka3-otp-calibrated-test.py
```

离线回归可传入 raw 与 calibrated 两个文件路径；应通过 `OK` 且字节完全相同。它验证布局/校验，不代表图像色彩或 ISP 画质验收。

## TFA9890 factory DSP live test

### RT5659 cold-initialization DAPM regression

```bash
CC=clang python3 fix_file/tests/mipad2-dapm-init-test.py
```

This extracts the actual machine-driver late-probe callback. Its ordering
model checks reset-default route sampling, control creation, DAC_REF selection,
warm registration and allocation/control/widget errors. A raw codec register
write in link init can leave the DAPM graph on IF_ADC2 even when the mixer and
hardware report DAC_REF. The test models that failure; it does not establish
speaker sound or replace a cold boot and post-resume listening check.

On hardware, a running PCM alone is insufficient: the active IF2 ADC Mux path
must include DAC_REF, the two TFA amplifiers must leave PWDN, and the physical
speakers must be heard. Do not use `amixer ... 0` then `... 2` before a cold-boot
acceptance check: that temporary repair would hide a broken initialization.

This test temporarily switches both speaker amplifiers from the stock `tfa989x` driver to the optional factory-DSP candidate. It only runs on the integrated 6.14 image and requires SSH/sudo access plus a candidate module matching the pinned SHA-256. Set `MIPAD2_HOST`, `MIPAD2_USER`, and `MIPAD2_PASSWORD`, then run:

```bash
python3 fix_file/tests/mipad2_tfa_dsp_test.py /path/to/snd_soc_tfa98xx_xiaomi.ko
```

The runner refuses the stable fallback kernel. It stops PipeWire/WirePlumber, checks every `/dev/snd/*` handle before unbinding, uses bounded playback through the OEM HiFi route, and restores the original audio services and stock drivers. Do not remove these handle gates: ASoC waits synchronously for ALSA files to close when a card component is unbound.

## AtomISP V4L2 ABI 双摄枚举回归

```bash
cc -O2 -Wall -Wextra -Werror -static \
  fix_file/tests/mipad2-atomisp-v4l2-enum-test.c -o /tmp/mipad2-atomisp-v4l2-enum-test
/tmp/mipad2-atomisp-v4l2-enum-test /dev/video0
```

只发出只读 `VIDIOC_ENUMINPUT` 和 `VIDIOC_ENUM_FRAMESIZES` 查询：
两路输入的三个 `reserved` 均须为 0；不存在的像素格式须返回
`EINVAL`；已公布的 `YU12` 尺寸须仍可枚举。默认不流摄像头、不改设置。
6.14 r4 真机基线明确失败：第二路 `reserved[1]=1`，无效格式被接受；
修复后必须重跑并确认双摄采流未退化。

## r6 native buffer completion tracing

See [r6 deployment and limitations](../MIPAD2_R6_DEPLOYMENT_7_2.md).
`mipad2-atomisp-buffer-trace-join.py --selftest` covers exact metadata joins,
including stream-start zero CSS IDs without fabricating ISYS correspondence.

## 7.2: Atom PMC snapshot before s2idle

For an authorized suspend test, enable `pmc_atom:pmc_atom_s2idle` and
`power:suspend_resume` in a dedicated tracefs instance before running
`mipad2-suspend-test.sh`. Save the trace with the script's PMC timer deltas.
The events are disabled by default; enabling them does not trigger suspend.

Each PMC record is one entry attempt, not proof of S0i3 residency. A single
suspend can contain more than one attempt. Compare the raw FUNC_DIS, D3
and power-island (PSS) masks across successful and missed S0i3 cycles.
`forced_clks` bit N corresponds to PMC clock N set to force-on. Zero means
none of the sampled PMC clocks were forced on, not that S0i3 was reached.

For an offline comparison, use a fresh dedicated instance per run with the
`global` trace clock. Use a fresh 32-digit lowercase hex capture ID (for
example, remove the hyphens from `/proc/sys/kernel/random/uuid`). Write
`mipad2-pmc:<id>:begin` and `mipad2-pmc:<id>:end` to that instance's
`trace_marker` around the single RTC test, then save its `trace` file.
Save combined RTC stdout and stderr prefixed by `INFO PMC trace capture: <id>`.
This reporting step does not suspend the machine or read it remotely.

```sh
python3 fix_file/tests/mipad2-pmc-s2idle-report.py \
  --run met.trace met.rtc.log --run missed.trace missed.rtc.log
```

The report rejects mismatched capture IDs, overwritten buffers, incomplete
entry/exit transitions and invalid RTC/residency records. Contrasted bits
are set in every observed attempt of one class and none of the other; they
are leads, not evidence that a device caused or entered S0i3.

## Optional PM1 capture for RTC attribution

The ordinary suspend test remains strict and still checks the ACPI RTC dispatch
counter. When that counter disagrees with a timed wake, collect an independent
diagnostic on the Mi Pad 2 7.2.15 kernel:

```sh
sudo bash fix_file/tests/mipad2-rtc-pm1-capture.sh /var/tmp/mipad2-rtc-pm1-1 12
sudo python3 -B fix_file/tests/mipad2-rtc-pm1-report.py /var/tmp/mipad2-rtc-pm1-1
```

The first command requests a real RTC-driven suspend through the existing
script. It does not override sleep inhibitors or change PM debug settings.
It requires tracefs, function-argument kretprobes, and an unused output path.
The files are private to root. It creates only a private trace instance
and removes just its own probes. Save traces privately and publish only
the scalar report; the raw trace includes kernel paths and task metadata.

A nonzero ordinary test result can still have a complete diagnostic capture.
The report separately checks the PM1 status/enable reads in the final ACPI
wake decision before no-IRQ resume, IRQ 9, the unchanged virtual PME child,
and the exact programmed RTC timer, including its callback after resume began.
The original gate, post-resume RTC dispatch count, and S0i3 threshold are
reported separately. A zero S0i3 result is still a power-residency failure.

On the physical R34, one cycle had PM1 status 0x0401 and enable 0x0520 at the
wake decision: RTC was the only enabled fixed condition. After resume started,
the SCI handler read the status and then observed enable 0x0120, with
`rtc_wake_off` captured between those reads. The dispatch count stayed zero
although RTC woke the system and the exact timer fired. In a different R34
cycle, and also on LPAT31, PM1 confirmed RTC wake with zero S0i3 residency.
This separates observed wake from low-power residency; it does not fix or
identify the cause of intermittent zero residency. See the
[physical evidence on PR #112](https://github.com/E7G/linux_latte/pull/112).
