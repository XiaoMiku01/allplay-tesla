# 开发文档

面向需要编译、调试或修改 allplay-tesla 的开发者。安装和使用见 [README](README.md)，版本相关的偏移量和 Build ID 见 [OFFSETS.md](OFFSETS.md)。

编译和单元测试都可以在本地完成，不需要连接车辆或手机。

## 构建环境

目标平台为 Linux x86-64，参考固件为 QtCar 2026.26.200.11。

- **macOS** 默认使用 Docker。首次运行时会按 [Dockerfile](Dockerfile) 构建 Ubuntu 24.04 工具链镜像 `local/allplay-tesla:native`，需要联网。之后以只读方式挂载源码和 Qt 头文件，在断网容器内编译。
- **Linux x86-64** 默认使用本机工具链，依赖包见 [Dockerfile](Dockerfile)。

所有构建目录都在项目的 `build/` 下。切换 `--docker` 和 `--native` 时请分开使用缓存，例如 `--build-dir host` 对应 `build/host/`。

### Qt 头文件

完整构建需要 Qt 的 Linux 头文件，版本必须与车机固件中的 Qt 一致。2026.26.200.11 使用 Qt 4.8.7，这也是默认值。其他固件用 `-DALLPLAY_QT_VERSION=4.x.y` 传入实际版本，只支持 Qt 4。头文件与该版本不符时会在配置阶段报错。每次运行 `build.sh` 都要传入，不传就恢复为默认值。如果编译 `allplay_sched4.so` 时提示 moc 不兼容，需要用该版本的 moc 重新生成 [moc_allplay_sched4.cpp](special/appbox-inject/moc_allplay_sched4.cpp)。将 `QT4_INCLUDE` 设为包含 `QtCore/QObject` 的目录。插件加载时使用宿主提供的 Qt 符号，不需要 Qt 库文件。

### libavformat

车机自带的 libavformat 缺少 HLS 和 MPEG-TS，因此接收器静态链接自己的一份。

[scripts/build-ffmpeg.sh](scripts/build-ffmpeg.sh) 下载 FFmpeg 6.1.5 官方源码（约 15 MB），校验 SHA-256，编译 MOV、HLS、MPEG-TS、AAC、FLV 解封装及 HTTP、HTTPS 支持，生成 `third_party/ffmpeg/libavformat.a`。从不含 FLV 的旧版升级时请先移走旧静态库并重新运行脚本。源码包和生成的库都由 Git 忽略。

- 下载中断时重新运行会续传。也可以自行下载 [ffmpeg-6.1.5.tar.gz](https://ffmpeg.org/releases/ffmpeg-6.1.5.tar.gz) 放到 `third_party/ffmpeg/`。
- 要重新编译，先删除 `libavformat.a`。

### Expat

DLNA 控制服务用 Expat 解析 SOAP XML。构建镜像安装 `libexpat1-dev`，目标系统提供 `libexpat.so.1`。

### libcurl

`libcurl.so.4` 运行时由车机提供。构建时链接由 [curl_stub.c](src/receiver/curl_stub.c) 生成的同名桩库，它只提供符号名，不进入发布包。

- 接收器用到新的 curl 函数时，需要在该文件中补上函数名，否则链接失败。
- 如需链接实际库文件，可传入 `-DALLPLAY_TARGET_CURL=/path/to/libcurl.so.4`，并把它依赖的 `libcares.so.2` 放在同一目录。传入空值则恢复使用桩库。

## 常用命令

```sh
# 完整构建，输出到 build/release/
./scripts/build.sh

# 只编译五个可执行程序，无需 Qt，输出到 build/no-plugin/
./scripts/build.sh --no-plugin

# 在 build/tests/ 编译并运行 CTest
./scripts/build.sh --test --jobs 4

# 在 build/tests-no-plugin/ 运行非插件测试
./scripts/build.sh --no-plugin --test

# 改用本机的 libavformat 和 curl，仅供本机测试
./scripts/build.sh --no-plugin --test --build-dir host -DALLPLAY_USE_SYSTEM_MEDIA=ON
```

测试程序在所选目录的 `tests/bin/` 下。[固件集成测试](tests/test_allplay_native.sh)单独使用 `build/integration/`，需要匹配版本的运行库和测试资源。

原生 QtCar 模式使用 `--qtcar-native`。`carplay-supervisor` 选择 `QTCAR_NATIVE` 模式并将该参数传给 `carplay-view`。插件使用编译宏 `ALLPLAY_QTCAR_NATIVE`。

## 构建产物

| 产物 | 源码 | 用途 |
| --- | --- | --- |
| `build/release/bin/allplay-rootd` | [src/rootd](src/rootd/) | 蓝牙、热点和设备管理 |
| `build/release/bin/allplay-usb` | [src/usb](src/usb/) | 独立的静态程序，导出固件信息和日志 |
| `build/release/bin/carplay-allplay` | [src/receiver](src/receiver/) | 接收投屏、解码和音频处理 |
| `build/release/bin/carplay-supervisor` | [src/supervisor](src/supervisor/) | 管理接收进程和显示进程 |
| `build/release/bin/carplay-view` | [src/view](src/view/) | X11 显示、触摸和设置界面 |
| `build/release/apps/AllPlayView/libAllPlayView.so` | [src/plugin](src/plugin/) | 通过宿主的 `LoadPlugin` 接口创建界面 |
| `build/release/inject/ptrace_call` | [special/appbox-inject](special/appbox-inject/) | 远程调用 QtCar 的 `dlopen` |
| `build/release/inject/allplay_sched4.so` | [special/appbox-inject](special/appbox-inject/) | 向应用栏注册 AllPlay |

`allplay-rootd` 在每次 QtCar 启动后调用 `inject/` 中的两个文件，把 AllPlay 注册到应用栏。

AllPlayView 绑定窗口后，在 Qt 主线程上每 5 秒检查一次启动器条目。只有条目缺失且原窗口和视图仍在时，才用当前视图补回图标。编辑底栏期间会暂缓恢复。已有条目不会重新添加，也不会改动驾驶员的收藏或强制显示被隐藏的应用。恢复成功时，QtCar 日志会出现 `AllPlay: restored missing launcher entry`。添加后仍查不到条目时，等待 30 秒再试。

### 图标

- [assets/allplay.png](assets/allplay.png)：应用栏图标，180×180，随插件安装。
- [assets/allplay-1254.png](assets/allplay-1254.png)：高清原图。构建时缩小后编进接收器，用于等待、连接和出错页面。
- [assets/logo.png](assets/logo.png)：README 使用的小图。

### 发布包

`cmake --install` 生成的目录结构如下，打包命令见 [README](README.md#2-打包)。

```text
allplay-tesla/
├── restart_media.sh          来自 special/legacy/
├── bin/                      五个可执行程序
├── apps/AllPlayView/         插件、app.conf 和图标
├── inject/                   ptrace_call 和 allplay_sched4.so
└── identity/                 可选，包含 identity.pk8 和 certificate.p7b
```

[InstallIdentity.cmake](cmake/InstallIdentity.cmake) 在安装时检查项目根目录的 `identity/`。默认仅在两个文件齐全时成对安装，权限为 `0600`。缺少任意一份时，安装仍可完成，并清理目标包里旧的这两个文件。源文件不受影响。编译过程无需身份文件。`phone-state/` 和 `wired-pair/` 是运行时创建的配对状态，不进入发布包。

即使源码目录里有身份文件，也可在安装时明确排除。Linux 下运行 `ALLPLAY_SKIP_IDENTITY=1 cmake --install build/release --prefix dist/allplay-tesla`。使用 README 中的 Docker 命令时，给 `docker run` 加上 `-e ALLPLAY_SKIP_IDENTITY=1`。升级时直接覆盖车机目录可能保留旧文件，发布包的清理只作用于本次安装目标。

## 运行机制

### MFi 配件认证

`allplay-rootd` 每次启动时先检查车载芯片，蓝牙和热点关闭时也会检查。当前验证的平台是 Tesla Poppyseed、AMD、CN 2026.26.200.11。[硬件实现](src/rootd/mfi_device.cpp) 核对 Tesla 厂商和 AMD MP2 适配器名称，只访问原厂 `/opt/functional-tests/test-apple_mfi_detect.sh` 指定的 `/dev/i2c-2`、地址 `0x10`。没有扫描其他总线，也不强制抢占已绑定的地址。寄存器定义参考 Apple [HomeKit ADK](https://github.com/apple/HomeKitADK/blob/master/HAP/HAPMFiHWAuth%2BTypes.h)。该适配器上选寄存器与读取要分开，芯片忙时只重试失败的步骤。

1. 检查 MFi 3.0 版本、自检标志和证书长度，分块读取 PKCS#7 证书。让芯片对本地随机生成的 32 字节摘要签名，用证书中的 P-256 公钥验签。芯片私钥留在芯片内。
2. 芯片不可用时才加载文件。文件身份也须通过本地签名和验签。两者都不可用时阻止 CarPlay 认证，保留设置页和 DLNA。状态快照 v5 在 v4 末尾追加 `mfi_missing`。只有值为 1 时「无线连接」旁才提示补齐文件，旧版或未知状态不提示。
3. 蓝牙 iAP2 和接收器共用同一身份。接收器通过 [本机通道](src/common/mfi_channel.cpp) 获取证书并完成 AirPlay 和会话内 iAP 认证。`/run/allplay-rootd.mfi` 是独立的 Unix 套接字。服务端检查接收器 UID、可执行文件及请求进程，接收器检查服务端 UID 和证书。只有 `rootd` 打开 I²C 设备或身份文件。芯片操作串行，认证途中失败不会切换证书。切换身份需一起重启守护进程和接收器，升级时也要同步更新设置页。

**验证方法**

- 在 Linux 测试构建目录执行 `ctest -R '^(install-identity|mfi-device|mfi-channel|rootd-iap2|rootd-state)$' --output-on-failure`。这些测试只用临时身份或模拟设备。设置页的显示、隐藏和旧版快照兼容性由 [test_carplay_view.py](tests/test_carplay_view.py) 覆盖。
- 单独检查硬件时，运行 `cmake --build build/tests --target mfi-probe`，在目标车机上单独运行 `build/tests/tests/bin/mfi-probe`。该程序不使用文件回退，不接受外部待签数据，也不随发布包安装。正在使用芯片的新版守护进程持有设备锁，此时直接查看它的启动日志。
- 配对时查看 `rootd.log`。启动行 `MFi source=chip` 或 `MFi source=files` 表示本地验签成功，`unavailable` 表示两种来源都不可用。看到 `MFi accepted by phone` 表示 iPhone 已返回 iAP2 认证成功消息。还需确认能建立 AirPlay 会话并投屏。本地验签无法确认 iPhone 对 CarPlay 的授权判断。

### U 盘诊断导出

`restart_media.sh` 先记录本次启动日志并启动 `allplay-usb --background`，再检查其余程序和音频。直接启动 `allplay-rootd` 时也会在初始化 D-Bus 之前启动同目录的程序。`/run/allplay-usb.lock` 防止重复运行，`/run/allplay-usb.log` 记录导出结果。单独启动导出程序不需要 Qt、音频或蓝牙服务。

每 5 秒检查系统已挂载的可写 USB 卷，包括 TeslaCam 盘，跳过临时、格式化和更新挂载。每个卷根目录的 `allplay-debug/` 约需 106 MiB，日志另占空间。QtCar 日志可能含个人信息，请只接入可信的 U 盘。

| 文件 | 来源及更新方式 |
| --- | --- |
| `manifest.json` | CPU 型号和架构、内核、固件版本、地区、平台、变体、构建时间、发布范围、Qt 版本，以及 `/etc/customer-version`、`customerVersion.txt` 和 `version.txt` 的原文 |
| 二进制文件和 `SHA256SUMS` | `QtCar`、`libQtCarGUI`、`libQtCarUIFramework`、`libQtCore` 和 `libc.so.6` 的实际文件。清单中有源路径、大小和 SHA-256 |
| `logs/*.log` | `/tmp/allplay-tesla/` 顶层当前日志，包括 `restart_media.log`、`rootd.log`、`rootd-inject.log`、`supervisor.log`，以及 `/run/allplay-usb.log` |
| `logs/qtcar.log` | 整份 `/var/log/qtcar/current`，不收集轮转归档 |

在 `allplay-debug/` 下运行 `sha256sum -c SHA256SUMS` 可校验已导出的二进制文件。固件资料缺失时仍会保存可用项，`complete` 为 `false`，约 60 秒后重试。日志由独立线程每 5 秒同步，源文件新增内容时只追加差异，轮转或截断后替换。日志独立于 `complete` 状态。

### 蓝牙

`allplay-rootd` 将原厂服务的 `adapterAddress`、udev 标记和 BlueZ 的 `Adapter1.Address` 对应起来，并向内核确认经典蓝牙（BR/EDR）已启用。HCI 编号可能变化。当前地址写入 `/run/allplay-rootd.adapter`，接收器在每次响应 AirPlay `/info` 时读取，快照无效时省略蓝牙标识。

#### 前后排支持范围

在 CN 2026.26.200.11 的 rootfs 中，`/usr/bin/is-tcu-available` 检查 `TCU0001:00`。有 TCU 时，`/usr/bin/bt-type` 选择 `qca-tcu` 或 `qca-elektra`，`/etc/sv/btd/run` 启动前排 `stack-synergy`。固件保留了 `bluez-tcu` 和 `btattach` 分支，这版选择脚本不会自动进入。带后屏和相应 USB 蓝牙硬件的车型由 `/etc/sv/btd-rear/run` 启动 `stack-bluez-rear`。

原厂前排可用 `com.tesla.BluetoothStack` 搜索和配对手机，但在其公开 D-Bus 接口中未找到注册自定义蓝牙服务或交付 RFCOMM 连接的接口。AllPlay 还需要 BlueZ 的 `ProfileManager1.RegisterProfile` 和 `Profile1.NewConnection` 来建立 iAP2 通道。只有原厂前排服务、没有对应 BlueZ 控制器时，前排无法用于当前的 CarPlay 流程。AllPlay 不切换原厂协议栈。

#### 选择和配对

自动选择会避开刚初始化失败的控制器，依次优先考虑已连接的 iAP 手机、实体控制器、已有 iAP 配对。虚拟 TCU 即使报告支持 BR/EDR，也可能无法搜索。两块控制器条件相当且都没有可用的 iAP 配对时，优先选择已上电、原厂地址匹配的前排。启动守护进程时可用 `ALLPLAY_BT_ADAPTER=front` 或 `rear` 固定到指定一侧，地址无法核实时不切换到另一侧。取消该变量或设为 `auto` 后重启守护进程即可恢复自动选择。

设置页仅在已识别且空闲的控制器上提供「配对新手机」。前排调用 `/BluetoothStack`，后排调用 `com.tesla.BluetoothStackRear` 的 `/BluetoothStackRear`。搜索和配对绑定到同一控制器和 D-Bus 服务进程，用户选中后再核对手机身份。实车前排 `deviceIds` 为 12 位十六进制，后排为带分隔符的 17 字符地址。匹配 BlueZ 设备时统一格式，调用原厂方法时保留原始 ID。多个不同 ID 对应同一地址时拒绝配对。仅后排调用 `setIncomingConnectionMode("phone", true)` 以允许手机主动连接。两侧的配对记录独立，切换后可能要在目标控制器上重新配对，原有记录无需清除。

#### 实车验证

在 P 挡、车速为零时，用本次构建的 `allplay-rootd` 只读检查控制器。该命令可以与正在运行的守护进程并存，不启动服务、不发布状态、不发起搜索。退出码 0 表示有匹配的控制器，1 表示没有，2 表示参数错误，3 表示无法可靠核实。找到控制器后仍需验证 iAP2。

```sh
ALLPLAY_BT_ADAPTER=auto  ./allplay-rootd --check-bluetooth
ALLPLAY_BT_ADAPTER=front ./allplay-rootd --check-bluetooth
ALLPLAY_BT_ADAPTER=rear  ./allplay-rootd --check-bluetooth
```

CN 2026.26.200.11 的 TCU 实车上，前排运行 `stack-synergy tcu`，原厂搜索可用，且保留了与后排同一台 iPhone 的配对记录。BlueZ 只列出后排 `hci0`，上述三次检查依次返回 0、1、0。原厂服务拒绝执行旧脚本临时替换的 `bt-type`，会误入 `stack-lgit`。系统也拒绝了 `btattach` 对 TCU 串口的访问。此配置不适用旧的 `bluez-on` 流程，继续使用后排。

1. 先只读核对两个 `btd` 进程的启动参数、`/var/run/btd/bt-front` 和 `/var/run/btd-rear/bt-rear`。比较两侧原厂地址与 BlueZ 控制器地址。仅有后排匹配时，检查日志中是否出现 `native front Bluetooth address has no matching BlueZ Adapter1`。
2. 确认前排存在匹配的 BlueZ 控制器后，再单独指定前排。核对设置页的前排标识、实际搜索结果、手机确认、iAP2 连接和无线投屏。原厂电话配对成功只能证明普通蓝牙配对可用。
3. 验证原车通话、后排耳机和原有手机重连。BlueZ 默认配对代理是全局的，需检查另一侧的原厂设备配对是否受到影响。

### 热点

热点开启后，守护进程识别实际接口、IPv4 和前缀长度。200.11 的 TCU 按 `eth0` 上的 VLAN 22 识别热点，板载无线网卡按 AP 模式及其网桥识别。结果写入 `/run/allplay-rootd.hotspot`，不包含热点名称或密码。接收器按当前热点核对新的控制连接。

两个快照文件均由 root 持锁，并以 `0640` 权限发布。设置页在开关下显示蓝牙控制器和热点的接口、IP，未找到设备或热点持续未就绪时显示红字。

### 热点共享 SIM 流量

在「高级功能」开启共享，或由 root 运行 `allplay-rootd --request sim-share on`。关闭用 `sim-share off`。共享独立于蓝牙，不会主动打开 Wi-Fi 热点。热点关闭或蜂窝链路中断时撤销转发，当前进程保留开关意愿，链路就绪后重新配置。重启 `rootd` 后默认关闭。

[rootd_sim_share.c](src/rootd/rootd_sim_share.c) 复用 200.11 的 `cellular` 表，要求其默认路由经过 `eth0.2`（VLAN 20，地址 `192.168.20.2`，网关 `192.168.20.1`），并检查两端的 IPv4 转发已启用。优先级 18220 的策略规则同时匹配当前热点入口和源子网。只追加受限的 `FORWARD` 和 `POSTROUTING` 规则，排除车内网等私有目的地址，仅放行已建立和相关连接的回包。不修改主路由表、全局转发开关或现有规则。安装失败时回滚，异常退出后下次启动按 `/run/allplay-rootd.sim-share.rules` 清理本进程添加的规则。

状态快照 v4 在 v3 末尾增加共享状态。新版设置页读取 v1–v3 时将此项显示为不可用。热点名和密码通过独立的本机套接字按需传递，`rootd` 校验设置页的 UID 和可执行文件后才从 ConnMan 读取。两项均不写入状态快照、规则记录或日志。关闭共享、热点失效或退出设置页会清除显示缓存。

「共享中」表示车机已配置转发。热点的 DHCP 仍由原车管理。实车验收时请核对手机的 IPv4 路由器是否为设置页显示的热点 IP（TCU 通常是 `192.168.22.2`），并确认 DNS 可用。若路由器为空或指向其他地址，手机的上网请求可能不会到达车机。可在测试设备上使用同网段的空闲地址、正确的子网掩码、车机热点 IP 作为网关和可用的公网 DNS 验证，测试后恢复自动配置。临时关闭手机自身的蜂窝数据，验证共享开关能控制上网，且关闭共享后本地 CarPlay 仍可用。

在测试构建目录执行 `ctest -R 'rootd-(sim-share|control|state|firewall)' --output-on-failure` 可验证规则范围、故障回滚和状态协议。设置页测试见 [test_carplay_view.py](tests/test_carplay_view.py)，使用模拟热点信息。

### 防火墙

CarPlay 和 DLNA 的本地通信规则仅添加到当前热点接口对应的专用链中，按实际子网和本机地址限定范围，出站还限定接收器 UID。接口变化、关闭开关或正常退出时，守护进程撤销本进程添加的规则。

SSDP 组播仅开放目的地址 `239.255.255.250` 的 UDP 1900，出站源端口也限定为 1900。单播响应、HTTP 控制和事件通知复用原有热点单播规则。首次升级 DLNA 时需要一起更新 `allplay-rootd` 和 `carplay-allplay`。

### CarPlay 画面解码

[NativeVideo](src/receiver/native_video.cpp) 核对 `renderD128` 的内核驱动和 X11 返回的 VA-API 驱动。支持 AMD 的 `amdgpu` 搭配 `radeonsi`，以及 Intel Atom 的 `i915` 搭配 `iHD` 或 `i965`。这项兼容只涉及视频处理，仓库中的 QtCar 配置仍仅适用于 AMD 车型的 2026.26.200.11 CN 固件。

当驱动提供 HEVC Main 的解码入口，且系统 FFmpeg 支持 HEVC VA-API 时，接收器在 `/info` 顶层提供 `hevcInfo`。手机在 SETUP 中也提出 `hevc` 时，接收器将它加入 `enabledFeatures`。后续 `/info` 与本次协商一致。这两个字段的用法参考了 [Redline 的实测记录](https://dashboard-docs.redline-labs.com/design/carplay-port.html#hevc-2026-08-02)和 [xcertplay 的能力声明](https://github.com/shilapi/xcertplay/blob/master/shared/src/main/java/com/shilapi/xcertplay/airplay/AirPlayInfoPlist.kt)。

排查时先看 `supervisor.log` 中的 `Screen HEVC offered`，再确认手机实际发来的配置。收到 `hvcC` 表示 H.265，收到 `avcC` 表示 H.264。首帧日志出现 `VAAPI HEVC active` 或 `VAAPI H.264 active` 即可确认硬解已经出帧。

直显失败时先回读硬解帧。H.264 硬解失败后可用原有参数和关键帧恢复软解。HEVC 硬解失败后，接收器在下一次 `/feedback` 回应后关闭一次控制连接，让手机重新协商 H.264。重连会中断当前音视频，是否自动重连取决于手机。收到新的 `avcC` 前不会把 HEVC 数据送入 H.264 解码器。普通投屏的软解状态持续到接收器进程重启。驻车播放器保留独立的 VA-API 引用，仍要求硬解。

在 Linux 测试构建中可单独运行以下三项 CTest 检查，无需 GPU。生成样片需要带 libx265 的 FFmpeg 命令行工具。

```sh
ctest --test-dir build/tests -R '^(vaapi-device|screen-negotiation|screen-decoder)$' --output-on-failure
cmake --build build/tests --target test-native-video
python3 tests/test_allplay_gpu.py --wide --hevc build/tests/hevc.bin
```

在具备匹配驱动和 X11 显示的目标系统上，使用生成的测试程序和样片验证 180 帧直显或回读。测试 H.264 时，在生成和播放命令中都去掉 `--hevc`。

```sh
./test-native-video --wide --hevc hevc.bin
ALLPLAY_RENDER=download ./test-native-video --wide --hevc hevc.bin
```

### 版本配套

升级时请一起更新 `restart_media.sh`、`allplay-usb`、`allplay-rootd`、`carplay-allplay`、`carplay-supervisor` 和 `carplay-view`。原生模式下，接收器通过帧头或 X11 消息传递视频编码和解码方式。旧版 supervisor 不支持转发新的帧头标记。`allplay-rootd` 与 `allplay_sched4.so` 也必须来自同一次构建，原因见 [OFFSETS.md](OFFSETS.md)。

## 代码结构

| 目录 | 内容 |
| --- | --- |
| [core](core/) | CarPlay、AirPlay 和 iAP2 协议实现 |
| [src](src/) | 五个可执行程序、插件，以及 [src/common](src/common/) 中的共享接口和车辆数据处理 |
| [platform/posix](platform/posix/)、[host](host/) | 网络和媒体后端 |
| [special](special/) | 应用栏注入和车机启动脚本 |
| [cmake](cmake/) | QtCar 配置文件 `qtcar.layout`、`qtcar.appbox` 和 `qtcar.buildids` |
| [tests](tests/)、[tools](tools/) | 测试和实验工具 |
| [third_party/AllPlay](third_party/AllPlay/) | 上游版本、许可和第三方声明 |

## 驻车视频的协议与测试

[DlnaService](src/receiver/dlna_service.cpp) 从已验证的 CarPlay 会话读取手机 IPv4，核对热点接口和驻车许可后启动 MediaRenderer。HTTP 优先使用热点地址的 TCP 8192，冲突时由系统分配，SSDP 公告包含实际端口。连接、热点或许可变化后销毁订阅和播放队列。AirPlay 与 DLNA 共享解码器，只有当前媒体的来源能通过网络控制该条目。

[DlnaRenderer](src/receiver/dlna_renderer.cpp) 提供 AVTransport、RenderingControl 和 ConnectionManager。收到 `SetAVTransportURI` 后暂存媒体，收到 `Play` 后加载。支持公网 HTTP(S) 标准端口、`bilivideo.cn` 和 `bilivideo.com` 子域的 4483、8082、9305 端口，以及当前配对手机在热点上提供的临时 HTTP(S) 媒体源。手机本地请求仅允许初始地址指定的协议、手机 IP 和非特权端口，逐次核对实际连接地址。DLNA 不复用 AirPlay 代理认证信息。

收到 `bilibili://projection` 时，只有 DIDL-Lite 同时提供可用的标准 HTTP 视频资源才能播放。接收器不会把私有协议发给网络加载器。失败日志包括 UPnP 错误码、固定的原因分类和是否检测到公网媒体资源，不输出请求正文。

排查 TV 投屏时，按顺序查看 `supervisor.log` 中的 `[DLNA] ready=1`、`ssdp_searches`、`http=description`、`http=SetAVTransportURI` 和 `http=Play`。设备缓存可能省略前几项。控制返回 200 表示命令已接受，播放成功还要检查 `[ParkVideo]` 的媒体加载、解码和显示帧数。

[ParkProtocol](src/common/park_protocol.cpp) 处理协商、队列、播放器控制和状态通知。启用驻车播放器时，在设备已有位图上增加视频、HLS 和 Video V2，编入代理传输的接收器还增加 bit 35。连接后第一次读取 `/info` 时车辆许可可能仍为假。只有实时车况与界面状态能授权播放，事件回执和媒体请求均无权改变许可。退出驻车、会话重建或更换条目会取消旧的资源请求。

[ParkClassic](src/common/park_classic.cpp) 在同一条已验证且协商了视频功能的 CarPlay 控制连接上处理 `/play`、`/rate`、`/scrub`、`/playback-info`、`/stop`、`/reverse` 和 `/action`。反向请求复用这条连接，未新增独立的普通 AirPlay 监听端口。

[ParkHttp](src/receiver/park_http.cpp) 处理 HTTP(S)、HLS 清单和分片。手机提供有效代理时，[ParkProxy](src/receiver/park_proxy.cpp) 将请求送往已验证的手机。手机回环媒体地址只能通过该代理访问。自定义协议通过 [ParkResourceChannel](src/common/park_resources.cpp) 向当前条目的发送端请求，单个回包内的媒体数据最多 7 MiB，清单最多 1 MiB。未实现受保护内容解密或离线缓存播放。诊断只记录地址类型、来源分类、时间与错误码，不记录原始媒体地址或代理认证值。

运行完整测试后，可在 Linux 构建环境单独执行以下回归检查。最后一行可选，用自备的明文 H.264 MPEG-TS 文件验证多级 HLS 解析和软件解码。正式接收器的视频显示仍使用 VA-API。

```sh
ctest --test-dir build/tests -R '^(dlna_|park_|iap_event|vehicle-inputs|rootd-firewall)' --output-on-failure
build/tests/tests/bin/test-park_http sample.ts
```

复测时保持 P 挡和零车速。检查 `profile=info` 的顶层和扩展位，再按顺序看 `route=player` 或 `route=classic`、`queue_source`、`source=opened`、`prepared`、`display` 和帧数。只有新建的 `stream_type=102` 表示观察到音频，不能据此认定播放器已经收到视频。
