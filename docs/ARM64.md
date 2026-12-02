# Arm64 移植计划

两个目标均为原生宿主，使用同一份 XC2 Switch 2 Edition 零售版 3.0.1 配置，将七个 NSO 模块举升为 C++。Linux 产物为 AArch64 ELF，macOS 产物为 Apple Silicon Mach-O。当前可运行的参照版本是上游 Windows x86-64，分支起点为 `b8d3c1e`。

## 当前进度

| 里程碑 | 已取得的结果 | 待验收 |
|---|---|---|
| 1 · 最小举升闭环 | 同一份自编 AArch64 程序在 Linux Arm64 和 Apple Silicon 上完成举升、编译和执行 | 已通过 |
| 2 · 无窗口运行时 | 两端均从只读文件卷加载 ELF，在带独立 TLS 的 guest 线程中执行，完成别名读写、权限切换、释放和正常退出。17 项同步测试和 13 项文件卷测试通过 | 已通过合成模块验收 |
| 3 · 零售版启动 | 七模块完成 ABI 校验和重定位，自编 rtld 经系统时钟调用跳转到 main。零售 SDK 的启动参数已接入主线程句柄，首次申请虚拟地址时会调用 SDK 初始化函数。已接入线程优先级与虚拟核心掩码、内存、进程信息、事件等待与地址仲裁，客体可经 sm: 和 fsp-srv 读取本地 RomFS，提交账号存档后可重新挂载并读回原始字节 | 真实 3.0.1 的跨模块调用、RomFS 和首帧 |
| 4 · 画面、声音与输入 | 已接入 NVN 命令队列、纹理上传、Vulkan 回放和画面输出。云端 Linux 的 Vulkan 软件驱动已通过真实队列提交与图像读回，清屏测试的 3072 个像素全部匹配。两端的输出管线可读回裁切、缩放及黑边像素。游戏 SDK 的 OutputStream 已接入 SDL3，自编音频通过同一接口写入并唤醒等待缓冲区的线程。SDK 过场接口能从自编样片读回 AV1 图像及六声道 Vorbis PCM。SDL 支持立体声与六声道，虚拟手柄可通过 SDK 读取 Plus 键和左摇杆 | 零售版命令流、标题画面、真实设备的声音和输入、过场及存档 |
| 5 · 本地安装与打包 | 已提供原生工具包：本地七模块构建、归档着色器翻译、运行时预填充入口及缓存复用。CI 从空目录解包，生成本地启动器。自编七模块程序第二次启动时创建 Vulkan 窗口并重新读取同一份着色器，文件内容和修改时间均保持不变 | 可启动的零售版安装包、首帧时生成的着色器和第二次游戏启动 |

在分支 CI 中打开一次成功的运行，从 Artifacts 下载与你的平台同名的 `xc2-arm64-tools-linux-arm64` 或 `xc2-arm64-tools-macos-arm64`。每份包含工具压缩包和 SHA-256 校验文件。CI 使用自编数据；零售版首帧、完整缓存和游玩体验仍待实机验收。[分支 CI 与下载](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions?query=branch%3Aport%2Farm64)

## Apple Silicon 虚拟地址空间决策

Horizon HIPC 描述符只能传递 39 位 guest 地址（`< 0x8000000000`）。七个举升模块从 `main`（`0x7100000000`）到 `rtld`（`0x7700000000`）使用固定基址，堆、栈和内核区也都位于 `[0x7000000000, 0x8000000000)`。

在已验证的 Apple Silicon macOS 上，`libmalloc` 默认会在上述高地址区随机建立映射，可能抢先占用客体地址。更早的进程启动阶段，XNU 已永久预留 `[0x0fc0000000, 0x1000000000)` 的 1 GiB commpage 区和 `[0x1000000000, 0x7000000000)` 的 384 GiB Apple GPU 地址区。低于 commpage 的最大连续空闲区实测约为 49–57 GiB。零售版 3.0.1 需要在 128 GiB VAMM 别名窗口内连续发出两次 60 GiB 虚拟预留，单次就已超过低位空间。若把恒等映射直接移至 `0x8000000000` 以上，HIPC 描述符会截断缓冲区指针的高位。

**当前采用方案 1。** Darwin 链接器在 `0x7000000000` 放置 64 GiB 的 Mach-O zero-fill 段。计入已验证的 ASLR 偏移后，该段仍覆盖 `[0x7100000000, 0x8000000000)`，使 `libmalloc` 无法抢占。POSIX 内存层按实际加载地址管理该段，释放映射时恢复匿名零填充和无访问权限。运行时优先寻找完整的 128 GiB 恒等映射窗口；在受 XNU 限制的机器上，从 commpage 下方选择连续空闲区并留出宿主库所需的空间。`nxrt::mem::alias_size()` 上报实际窗口大小。超出范围的物理内存或别名映射请求会失败并记录诊断。

**零售版验收。** 3.0.1 的物理内存上限约为 9 GiB。优先在真实转储上验证 `VammManager::AllocateAddressRegion` hook，将单次 60 GiB 虚拟预留限制到两次都能容纳的大小（例如各 20 GiB）。若分配器接受该跨度，即可沿用当前举升器。若必须保留完整 128 GiB 窗口，则需在 macOS 上保持客体范围 `[0x2000000000, 0x4000000000)`，将宿主映射置于 `>= 0x8000000000`，并在 nxrecomp 生成的访存指令及运行时所有消费客体指针的位置加入地址翻译。Linux Arm64 没有 XNU 的 GPU 预留区，继续使用 39 位范围内的 128 GiB 恒等映射。

Apple Silicon 合成测试已验证窗口内的物理页映射、窗口外 60 GiB 请求的拒绝，以及多次关闭和初始化后栈地址仍受保护。19 项涉及固定地址的测试各连续启动 10 次全部通过。七模块播放器连续启动 5 次，每次均在预定基址加载全部模块，完成从 rtld 到 main 的调用并返回测试约定值 23。

## 从哪里开始

| 部件 | 已有实现 | 移植时先解决的问题 |
|---|---|---|
| 举升器及 ABI | [构建文档](BUILD.md)记录了固定版本的 nxrecomp 源码包和校验值，[本地补丁](../tools/lifter/README.md)记录了零售版指令和游戏配置 | 先核对实际举升器的头文件与运行时 ABI，再用相同版本生成、编译测试模块。仓内 fefw 的头文件可供早期测试 |
| 内核与内存 | [运行时 CMake](../third_party/fefw-recomp/runtime/CMakeLists.txt)显式要求 Windows，内存读写助手直接把 guest 地址当作宿主指针 | 在两个平台分别验证 guest 固定映射、别名和宿主页大小，再拆出内存、线程、时钟与异常处理的宿主实现 |
| 链接与启动 | [发布工程](../xc2/release/CMakeLists.txt)链接 Win32 库并通过 .def 导出接口，[模块表](../xc2/src/xc2_modules.h)由玩家本地生成的程序传给运行时 | 保持模块注册协议，分别验证 ELF 和 Mach-O 的符号可见性、动态库查找以及七模块链接 |
| 图形与音频 | 现有图形路径通过 SDL3 和 Vulkan 重放 NVN/NVN2，声音输出依赖 Windows | Linux 先验证原生 Vulkan，macOS 先用 MoltenVK 枚举设备并核对回放所需特性；为声音输出接入跨平台后端 |

原生播放器接入了显示、GPU 驱动、账户、电源、设置、时钟及 applet 服务。HID 服务会把采样结果写入游戏映射的共享内存，时钟服务按宿主时区提供当地日期及夏令时转换。SDK 可创建显示层、取得原生窗口并等待垂直同步。游戏任务通过 SDK 的纤程接口挂起，可在另一个工作线程恢复。

## 代码清理与复用范围

- **两端复用。** 七模块配置中的索引用于解析跨模块导入，启动程序通过模块注册接口把举升代码交给运行时。移植链接步骤时需保留这两项约定。[游戏配置](../xc2/recomp/xc2ns2/config.py) · [模块接口](../xc2/src/xc2_modules.h)
- **Windows 对照。** `build-release.ps1` 和 `make-package.ps1` 记录了 3.0.1 如何链接七个模块、装配运行时和准备玩家本地构建。在两个 Arm 目标验证对应流程前，这些脚本可用于复现上游行为。Windows 零售版使用 [play-301.cmd](../tools/run/play-301.cmd)，60 fps 使用 `-60`。分支已移除早期 NS2 开发版及 3.0.0 实验版启动脚本。
- **混合在同一函数中的功能。** `arm_ns1_probe()` 既注册 NS1 专用诊断，也读取启动器的渲染尺寸锁定设置。清理这部分时，先按零售版的 hook 位点和配置调用拆分，再验证分辨率锁定。[启动代码](../xc2/src/xc2_boot.cpp) · [零售版位点](../xc2/sites/sites-main.txt)

## 里程碑与验收

1. **最小举升闭环。** 从固定的 nxrecomp 源码包和补丁建立可复现的构建，用自编 AArch64 小程序覆盖整数、浮点、向量和独占访存。两个宿主各自编译、链接并运行生成代码，逐项核对预期结果。
2. **无窗口运行时。** 在两台宿主机上预留 guest 地址区间，验证同一物理页经两个别名读写、保护切换和释放。覆盖 4 KiB guest 页与实际宿主页粒度，记录冲突地址或无法表示的权限组合。通过后接入线程、TLS、同步和文件服务，用合成模块完成一次无窗口启动并正常退出。
3. **零售版启动。** 将 `main`、`sdk`、`subsdk0..3`、`rtld` 从开发者自己的 3.0.1 转储举升并链接。对照 Windows 启动日志，验收模块注册、跨模块调用、RomFS 挂载和首帧提交。记录两个目标各自的首个分歧点。
4. **画面、声音与输入。** Linux 在原生 Vulkan 驱动上验证，macOS 在 MoltenVK 上记录设备特性及所需替代路径。每个平台分别验收可见标题画面、手柄输入、连续音频、过场播放和读写存档。
5. **本地安装与打包。** 分别从干净目录安装，在本机完成游戏派生产物的构建。着色器准备沿用归档扫描、运行时预填充和追加缓存流程。验收第二次启动能复用缓存，发行包只含可分发组件。

第一阶段分三步验收：

| 编号 | 可交付结果 | 验收条件 |
|---|---|---|
| M1a | 固定版本 `nxrecomp_add_module` 的宿主编译配置 | Linux 和 macOS 的 AArch64 编译器可编译举升模块，x86-64 继续使用其独占访存所需的编译选项 |
| M1b | 从自编 AArch64 ELF 到宿主可执行文件的构建入口 | 构建时举升，运行时经生成的模块描述符调用函数，核对整数、浮点、向量及独占访存的计算结果 |
| M1c | 两个目标的原生执行记录 | 同一份输入在 Linux arm64 和 Apple Silicon runner 上均通过 M1b 后，再验收第二阶段的内存映射 |

当前验证结果：M1a 已交叉编译并链接出 Linux AArch64 ELF 和 macOS arm64 Mach-O。M1b 的 11 条 guest 指令全部完成举升，在 Linux x86-64 对照机执行通过。M1c 已通过 Linux Arm64 和 Apple Silicon 的原生执行。[CI 记录](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/runs/46619650153)

## 当前可运行的检查

### 举升并运行一个 AArch64 程序

从仓库目录在 Bash 中执行以下命令。需要 CMake 3.25 或更新版本、C++20 编译器、Python 3.12、`patch` 和构建工具（Make 或 Ninja）。首次配置会按锁文件下载举升器并校验 SHA-256，源码和生成物均在临时目录内。Zig 只负责生成测试输入，在 macOS 上也生成相同格式的 AArch64 ELF。

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
python3 -m venv "$out/venv"
source "$out/venv/bin/activate"
cmake -S "$repo/xc2/tests/lift" -B "$out/build"
python -m pip install -r "$out/build/_deps/xc2_nxrecomp-src/recomp/requirements.txt" ziglang==0.14.1
cmake --build "$out/build" --parallel 2
ctest --test-dir "$out/build" --output-on-failure
```

测试使用运行时加载 ELF、链接并注册两个举升函数。入口函数在独立宿主线程上读取 guest TLS 中的线程句柄和线程指针，再通过 guest 寄存器间接跳转到计算函数。输入 ELF 通过只读文件卷读取。宿主在固定的主堆地址写入输入，通过同一后备文件的另一映射执行 guest 写入，再从主堆读取结果。它把四个浮点乘积截断并求和，用 128 位独占读写更新一对整数，再返回两数之和。输入向量确定时，宿主必须同时读到 `(12, 11)` 和返回值 `23`。[AArch64 输入](../xc2/tests/lift/guest.S) · [结果校验](../xc2/tests/lift/host.cpp)

同一次 CTest 还运行 17 项 SDK 同步测试、26 项内核同步测试、25 项进程信息测试和 13 项文件卷测试，覆盖互斥锁、条件变量、事件、信号量、只读文件及存档提交中断后的恢复。

如需一起测试声音输出，在配置时增加 `-DNXRT_BUILD_AUDIO=ON`。这会编译与桌面版本相同的固定版本 SDL3。无显示服务的 Linux CI 另加 `-DSDL_UNIX_CONSOLE_BUILD=ON`。音频测试向独立的立体声和六声道流提交 PCM 数据，检查队列按设备时钟排空；CI 使用 SDL 虚拟音频设备，实际扬声器输出待验收。增加 `-DNXRT_BUILD_INPUT=ON` 可运行手柄测试，覆盖连接、按键、摇杆及断开后清除状态。

过场解码使用 dav1d、Vorbis 和 Ogg。Ubuntu 安装 `pkg-config libdav1d-dev libvorbis-dev libogg-dev`，macOS 用 Homebrew 安装 `pkgconf dav1d libvorbis libogg`。播放器默认开启过场解码。单独运行测试时，增加 `-DNXRT_BUILD_MEDIA=ON`。

增加 `-DNXRT_BUILD_GRAPHICS=ON` 会编译桌面版本使用的 Vulkan 设备层、NVN 局部清屏和最终画面输出管线。图形测试需要 Vulkan 1.3 驱动和 Khronos validation layer；清屏测试从图像读回像素并核对通道与边界。画面输出测试使用自编图案核对裁切、黑边和缩放效果。

### 在本地构建七模块启动程序

将 `XC2_EXEFS` 设为自己解包的 3.0.1 ExeFS 绝对路径，将 `XC2_INSTALL` 设为本地安装目录的绝对路径。沿用上面的 Python 虚拟环境，从仓库目录执行：

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
cmake -S "$repo/xc2/recomp" -B "$out" -DXC2_EXEFS="$XC2_EXEFS"
python -m pip install -r "$out/_deps/xc2_nxrecomp-src/recomp/requirements.txt"
cmake --build "$out" --target xc2_boot --parallel 2
cmake --install "$out" --prefix "$XC2_INSTALL"
```

构建按固定游戏配置的索引和基址举升七个 NSO。已有 hook 位点表的模块使用仓库里的位点表。模块库保存在本地构建目录，安装步骤生成 `$XC2_INSTALL/xc2_boot`。将 `XC2_ROMFS` 设为 RomFS 的绝对路径，执行 `"$XC2_INSTALL/xc2_boot" --exefs "$XC2_EXEFS" --romfs "$XC2_ROMFS" --log "$XC2_INSTALL/boot.log"` 可查看各模块注册、重定位和 rtld 入口。默认无窗口启动。传入 `--gfx window` 会在 SDL 窗口中建立 Vulkan 表面及交换链。真实零售版首帧仍待验收。单独构建七个静态库可使用目标 `xc2_modules`。

### 安装 Arm64 开发工具包

在分支的 [CI 运行列表](https://github.com/Rene-Zhou/xc2-ns2-recomp-arm/actions/workflows/ci.yml?query=branch%3Aport%2Farm64) 中选择对应平台的 `xc2-arm64-tools` 产物。下载并解开 Actions 的 ZIP，里面是工具包和 SHA-256 校验文件。Linux 对应 `linux-arm64`，Apple Silicon 对应 `macos-arm64`。在下载目录执行：

```bash
shasum -a 256 -c xc2-arm64-tools-*.tar.gz.sha256
kit=$(mktemp -d)
tar -xzf xc2-arm64-tools-*.tar.gz --strip-components=1 -C "$kit"
```

从空目录安装需要 Python 3.12、CMake 3.25 以上、C++20 编译器、`patch`、pkg-config 和上文列出的过场解码库。

**Linux** 桌面安装需要 Vulkan 1.3 驱动、Vulkan loader 和至少一个 SDL 桌面后端。Ubuntu CI 使用以下 X11 开发包：

```bash
sudo apt-get install libx11-dev libxext-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev
```

Ubuntu 的 Vulkan loader 包为 `libvulkan1`，CI 使用 `mesa-vulkan-drivers`。也可以选择 Wayland，安装所在发行版提供的 `wayland-client`、`wayland-egl`、`wayland-cursor`、EGL、xkbcommon 开发文件和 `wayland-scanner`。SDL 在配置时检查可用后端。开发者手动配置无窗口构建时，可显式传入 `-DSDL_UNIX_CONSOLE_BUILD=ON`。使用 `-DNXRT_BUILD_GRAPHICS=OFF` 可关闭 Vulkan 图形后端。

**macOS** 使用 Homebrew 安装 MoltenVK 和 Vulkan loader。在运行安装器及播放器的终端设置与 CI 一致的驱动和动态库路径：

```bash
brew install molten-vk vulkan-loader pkgconf dav1d libvorbis libogg
export VK_DRIVER_FILES="$(brew list molten-vk | awk '/MoltenVK_icd.json$/ {print; exit}')"
export DYLD_FALLBACK_LIBRARY_PATH="$(brew --prefix molten-vk)/lib:$(brew --prefix vulkan-loader)/lib:$(brew --prefix)/lib:/usr/local/lib:/usr/lib"
```

设置三个绝对路径后运行：

```bash
python3 "$kit/tools/setup/xc2_setup.py" --install-arm64 --install "$XC2_INSTALL" \
    --exefs "$XC2_EXEFS" --romfs "$XC2_ROMFS"
```

安装器连接本地转储目录，为举升器建立 Python 环境，编译七模块程序，然后依次完成归档扫描和运行时预填充。每一步的结果记录在 `$XC2_INSTALL/setup/status.json`。

工具包内的翻译器自带 .NET 运行时。上节的七模块构建命令也适用于解包目录，将源码路径改为 `"$kit/xc2/recomp"`。本地构建工具包的步骤见[安装工具说明](../tools/setup/README.md)。

`python3 "$kit/tools/setup/xc2_setup.py" --prepare-cache --install "$XC2_INSTALL"` 从本地 `romfs/bf2.ard` 生成归档缓存，然后调用安装目录的 `xc2_boot` 采集游戏运行时才生成的着色器。尚未本地链接启动程序时，安装器会报告缺少的文件。已链接时，预填充仍需运行时提交实际游戏画面才能完成。本地预填充等待玩家退出；终端会提示何时可按 Ctrl+C 结束采集。已经收集到的块会翻译并保留，未取得首帧时安装器保留未完成状态。原生启动程序会读取安装生成的着色器索引。自编客体调用同一套 NVN 入口注册着色器时，运行时能采集归档里没有的 SM86 代码和控制块。3.0.1 的完成标记同时核对三个条件：真实渲染帧、归档清单中至少 12,132 个已有译文、游戏实际请求过的至少 5 个归档外译文。已有完整安装可复用这些记录。刷新时会保留仅存在于旧压缩包中的有效着色器。自动测试还覆盖从已有压缩包读回着色器、缩短预加载顺序时保留旧条目，以及未写完的新包保留旧缓存。游戏二次启动仍待验收。

本地安装的启动入口是 `"$XC2_INSTALL/xc2-play"`。它从安装目录读取 3.0.1 配置、ExeFS、RomFS 和已有着色器缓存，日志写入 `logs/player.log`。启动器默认打开 SDL 窗口，显式传入 `--gfx headless` 可无窗口运行。安装、预填充和游玩共用单实例锁。

### 单独检查宿主 ABI

CI 在 `linux-arm64` 和 `macos-arm64` 原生 runner 上编译并执行一个小程序，检查 vendored ABI 中的向量布局及 128 位独占读写。输入是进程内的一个对齐变量；完整举升器、游戏转储、图形驱动和 Windows 运行时都不参与。可从 checkout 中用 Bash 复现：

```bash
repo=$(git rev-parse --show-toplevel)
out=$(mktemp -d)
libs=()
if [[ $(uname -s) == Linux ]]; then libs+=(-latomic); fi
c++ -std=c++20 -I"$repo/third_party/fefw-recomp/recomp/include" \
  "$repo/xc2/tests/host_abi.cpp" "$repo/xc2/src/rt_stub.cpp" \
  "${libs[@]}" -o "$out/xc2-host-abi" && "$out/xc2-host-abi"
```

程序退出码为 0 表示该宿主通过检查。两个 Arm 目标的游戏启动和性能数据待实机验证。
