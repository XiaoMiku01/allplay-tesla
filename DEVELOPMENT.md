# 开发文档

面向需要编译、调试或修改 allplay-tesla 的开发者。安装和使用见 [README](README.md)，版本相关的偏移量和 Build ID 见 [OFFSETS.md](OFFSETS.md)。

编译和单元测试都可以在本地完成，不需要连接车辆或手机。

## 构建环境

目标平台为 Linux x86-64，参考固件为 QtCar 2026.26.200.11。

- **macOS** 默认使用 Docker。首次运行时会按 [Dockerfile](Dockerfile) 构建 Ubuntu 24.04 工具链镜像 `local/allplay-tesla:native`，需要联网。之后以只读方式挂载源码和 Qt 头文件，在断网容器内编译。
- **Linux x86-64** 默认使用本机工具链，依赖包见 [Dockerfile](Dockerfile)。

可用 `--docker` 或 `--native` 指定环境，切换时请用 `--build-dir` 指定不同的构建目录。

### Qt 头文件

完整构建需要 Qt 的 Linux 头文件，版本必须与车机固件中的 Qt 一致。2026.26.200.11 使用 Qt 4.8.7，这也是默认值。其他固件用 `-DALLPLAY_QT_VERSION=4.x.y` 传入实际版本，只支持 Qt 4。头文件与该版本不符时会在配置阶段报错。每次运行 `build.sh` 都要传入，不传就恢复为默认值。如果编译 `allplay_sched4.so` 时提示 moc 不兼容，需要用该版本的 moc 重新生成 [moc_allplay_sched4.cpp](special/appbox-inject/moc_allplay_sched4.cpp)。将 `QT4_INCLUDE` 设为包含 `QtCore/QObject` 的目录。插件加载时使用宿主提供的 Qt 符号，不需要 Qt 库文件。

### libavformat

车机自带的 libavformat 缺少 HLS 和 MPEG-TS，因此接收器静态链接自己的一份。

[scripts/build-ffmpeg.sh](scripts/build-ffmpeg.sh) 下载 FFmpeg 6.1.5 官方源码（约 15 MB），校验 SHA-256，只编译 MOV、HLS、MPEG-TS、AAC 解封装及 HTTP、HTTPS 支持，生成 `third_party/ffmpeg/libavformat.a`。只需运行一次，源码包和生成的库都由 Git 忽略。

- 下载中断时重新运行会续传。也可以自行下载 [ffmpeg-6.1.5.tar.gz](https://ffmpeg.org/releases/ffmpeg-6.1.5.tar.gz) 放到 `third_party/ffmpeg/`。
- 要重新编译，先删除 `libavformat.a`。

### libcurl

`libcurl.so.4` 运行时由车机提供。构建时链接由 [curl_stub.c](src/receiver/curl_stub.c) 生成的同名桩库，它只提供符号名，不进入发布包。

- 接收器用到新的 curl 函数时，需要在该文件中补上函数名，否则链接失败。
- 如需链接实际库文件，可传入 `-DALLPLAY_TARGET_CURL=/path/to/libcurl.so.4`，并把它依赖的 `libcares.so.2` 放在同一目录。传入空值则恢复使用桩库。

## 常用命令

```sh
# 完整构建，输出到 build/
./scripts/build.sh

# 只编译四个进程，无需 Qt，输出到 build-no-plugin/bin/
./scripts/build.sh --no-plugin

# 在独立目录构建测试程序并运行 CTest
./scripts/build.sh --test --build-dir build-tests --jobs 4

# 缺少 Qt 头文件时也可以运行非插件测试
./scripts/build.sh --no-plugin --test --build-dir build-tests-no-plugin

# 改用本机的 libavformat 和 curl，仅供本机测试
./scripts/build.sh --no-plugin --test --build-dir build-host -DALLPLAY_USE_SYSTEM_MEDIA=ON
```

测试程序在所选目录的 `tests/bin/` 下，模拟手机使用其中的 `allplay-loopback`。[固件集成测试](tests/test_allplay_native.sh)独立于 CTest，需要另行提供匹配版本的运行库和测试资源。

原生 QtCar 模式使用 `--qtcar-native`。`carplay-supervisor` 选择 `QTCAR_NATIVE` 模式并将该参数传给 `carplay-view`。插件使用编译宏 `ALLPLAY_QTCAR_NATIVE`。

## 构建产物

| 产物 | 源码 | 用途 |
| --- | --- | --- |
| `build/bin/allplay-rootd` | [src/rootd](src/rootd/) | 蓝牙、热点和设备管理 |
| `build/bin/carplay-allplay` | [src/receiver](src/receiver/) | 接收投屏、解码和音频处理 |
| `build/bin/carplay-supervisor` | [src/supervisor](src/supervisor/) | 管理接收进程和显示进程 |
| `build/bin/carplay-view` | [src/view](src/view/) | X11 显示、触摸和设置界面 |
| `build/apps/AllPlayView/libAllPlayView.so` | [src/plugin](src/plugin/) | 通过宿主的 `LoadPlugin` 接口创建界面 |
| `build/inject/ptrace_call` | [special/appbox-inject](special/appbox-inject/) | 远程调用 QtCar 的 `dlopen` |
| `build/inject/allplay_sched4.so` | [special/appbox-inject](special/appbox-inject/) | 向应用栏注册 AllPlay |

`allplay-rootd` 在每次 QtCar 启动后调用 `inject/` 中的两个文件，把 AllPlay 注册到应用栏。

### 图标

- [assets/allplay.png](assets/allplay.png)：应用栏图标，180×180，随插件安装。
- [assets/allplay-1254.png](assets/allplay-1254.png)：高清原图。构建时缩小后编进接收器，用于等待、连接和出错页面。
- [assets/logo.png](assets/logo.png)：README 使用的小图。

### 发布包

`cmake --install` 生成的目录结构如下，打包命令见 [README](README.md#2-打包)。

```text
allplay-tesla/
├── restart_media.sh          来自 special/legacy/
├── bin/                      四个进程
├── apps/AllPlayView/         插件、app.conf 和图标
├── inject/                   ptrace_call 和 allplay_sched4.so
└── identity/                 identity.pk8 和 certificate.p7b
```

`identity/` 取自项目根目录，缺少文件时安装阶段会失败。编译过程不读取其中的内容。`phone-state/` 和 `wired-pair/` 是运行时创建的配对状态，不进入发布包。

## 运行机制

### 蓝牙

`allplay-rootd` 根据 BlueZ 和内核报告选择支持经典蓝牙的控制器，优先考虑可用的手机连接和配对。它把当前地址写入 `/run/allplay-rootd.adapter`。接收器在每次响应 AirPlay `/info` 时读取，快照无效时省略蓝牙标识。

### 热点

热点开启后，守护进程识别实际接口、IPv4 和前缀长度。200.11 的 TCU 按 `eth0` 上的 VLAN 22 识别热点，板载无线网卡按 AP 模式及其网桥识别。结果写入 `/run/allplay-rootd.hotspot`，不包含热点名称或密码。接收器按当前热点核对新的控制连接。

两个快照文件均由 root 持锁，并以 `0640` 权限发布。设置页在开关下显示蓝牙控制器和热点的接口、IP，未找到设备或热点持续未就绪时显示红字。

### 防火墙

规则仅添加到当前热点接口对应的专用链中，按实际子网和本机地址限定范围，出站还限定接收器 UID。接口变化、关闭开关或正常退出时，守护进程撤销本进程添加的规则。

### 版本配套

升级时请一起更新 `allplay-rootd`、`carplay-allplay`、`carplay-supervisor` 和 `carplay-view`。原生模式下，接收器通过帧头标记软件解码和硬件解码，旧版 supervisor 不支持转发这些标记。`allplay-rootd` 与 `allplay_sched4.so` 也必须来自同一次构建，原因见 [OFFSETS.md](OFFSETS.md)。

## 代码结构

| 目录 | 内容 |
| --- | --- |
| [core](core/) | CarPlay、AirPlay 和 iAP2 协议实现 |
| [src](src/) | 四个进程、插件，以及 [src/common](src/common/) 中的共享接口和车辆数据处理 |
| [platform/posix](platform/posix/)、[host](host/) | 网络和媒体后端 |
| [special](special/) | 应用栏注入和车机启动脚本 |
| [cmake](cmake/) | QtCar 配置文件 `qtcar.layout`、`qtcar.appbox` 和 `qtcar.buildids` |
| [tests](tests/)、[tools](tools/) | 测试和实验工具 |
| [third_party/AllPlay](third_party/AllPlay/) | 上游版本、许可和第三方声明 |
