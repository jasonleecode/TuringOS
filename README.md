# TuringOS

基于 [Fiasco](https://l4re.org/) 微内核构建的操作系统。Fiasco 是一个 L4 家族的微内核，TuringOS 在其之上通过 L4Re 运行时环境提供驱动和应用程序支持。

[系统架构与资源隔离](docs/architecture/architecture.md) · [启动配置](docs/architecture/boot-entry-config.md) · [实时验证](docs/architecture/rt-validation.md) · [跨核设备服务与十项开发进展](docs/architecture/rt-service.md)

<img width="731" height="837" alt="1770173627060" src="https://github.com/user-attachments/assets/edbfe07f-9838-4da2-aceb-39474c17de3c" />


## 目录结构

```
TuringOS/
├── kernel/  l4re/  l4mk/       # 固定版本的微内核、运行环境和构建工具
├── pkg/
│   ├── turingos-interfaces/    # 公共 IPC 协议和设备表
│   ├── runtime/                # 客户端、VFS、日志和基础库
│   ├── services/               # 进程、设备、网络、存储和实时管理器
│   ├── drivers/                # 总线和设备驱动
│   ├── apps/                   # Shell、命令、桌面和示例
│   ├── benchmark/  devkit/     # 目标端测试程序和 SDK
│   └── bootstrap/              # 引导程序
├── conf/
│   ├── boards/<board>/         # 板级参数、内核模板和设备资源
│   ├── profiles/               # minimal、dev、rt、bench 的模块与 Ned 脚本
│   ├── examples/               # 额外示例和可选 VM
│   └── products.json           # 产品入口、板型与根包
├── tools/{build,run}/          # 宿主构建和启动工具
├── tests/{host,qemu,hardware}/ # 跨组件测试和实体板采集验收
├── docs/{architecture,boards,reviews}/
├── patches/                    # 固定版本基础工程的本地补丁
├── build.sh  run_qemu*.sh      # 稳定命令行入口
├── Kconfig  Makefile
└── build/                      # 默认输出目录
```

使用 `./build.sh --list-packages` 查看构建名与实际路径。比如 `--pkg rtmgr` 和 `--pkg services/rtmgr` 都指向 `pkg/services/rtmgr`。原有输出目录和产品清单沿用构建名。嵌套的 lwext4 与 LVGL 子模块保留在 `pkg/filesystem/ext4/contrib` 和 `pkg/lvgl/liblvgl/src/lvgl`。详见[源码布局与构建](docs/architecture/source-layout.md)。

## 支持的目标板

| 目标板 | SoC / 架构 | `--board` 参数 | 备注 |
|--------|-----------|----------------|------|
| QEMU ARM Virt | Cortex-A15 (ARMv7) | `virt` | **主力开发 / 验证平台**，功能最完整（`run_qemu_virt.sh`） |
| Raspberry Pi 4B | ARM64 (AArch64) | `rpi4`（CLI 默认） | QEMU 需提供 raspi4b 机型 |
| BeagleBone Black | AM335x / ARM | `bbb` | 仅支持真机部署 |
| i.MX6UL | Cortex-A7 (ARMv7) | `imx6ul` | QEMU `mcimx6ul-evk` |

## 环境依赖

- **交叉编译工具链**（上游要求 GCC 11+，本项目 virt/bbb/imx6ul 统一用 GCC 12）
  - RPi4 (ARM64): `aarch64-elf-gcc` (macOS: `brew install aarch64-elf-gcc`)
  - virt / BBB / imx6ul (ARMv7): `arm-linux-gnueabihf-gcc` (macOS: `brew tap messense/macos-cross-toolchains && brew install arm-unknown-linux-gnueabihf`)
- **GNU Make 4+** — macOS 自带 Make 3.81 过旧，需 `brew install make`（脚本会自动检测 `gmake`）
- **Perl、Python 3.8+** — 内核构建、包注册与依赖查询需要
- **flex / bison** — menuconfig 功能需要
- **QEMU**（可选）— `brew install qemu`，用于 virt / RPi4 模拟测试

可通过 `CROSS_COMPILE` 环境变量覆盖默认工具链前缀：

```bash
export CROSS_COMPILE=aarch64-none-elf-
```

## 快速开始

```bash
# 推荐：构建并在 QEMU 运行 virt 平台（功能最完整）
./build.sh --board virt all && ./run_qemu_virt.sh

# 完整构建 (CLI 默认 RPi4)
./build.sh

# 仅构建内核
./build.sh kernel

# 仅构建 L4Re 运行时
./build.sh l4re

# 检查入口所需模块并生成引导镜像，复用已有内核
./build.sh bootstrap

# 交互式驱动配置
./build.sh menuconfig

# 清理当前板的中间产物和镜像
./build.sh clean
```

每个板型使用独立的配置和构建目录。以下命令配置 virt 开发镜像、重建一个包及其使用方，并运行 SMP 回归测试。

```sh
make BOARD=virt menuconfig
./build.sh --board virt all
ENTRY=lvgl-demo ./build.sh --board virt --pkg klog
tests/qemu/ci_smp_smoke.sh -n 2
# 冷构建、重链、按板清理和最小镜像回归
tests/host/ci_build_smoke.sh
```

`allnoconfig` 关闭可选产品包，保留板级启动所需的架构和驱动配置。关闭 `PKG_NATIVE_SHELL` 后默认生成 `minimal`。显式设置 `ENTRY` 可构建指定测试入口及其依赖。发布路径为 `build/artifacts/<板型>/<入口>/bootstrap.elf`；`BUILD_OUT` 可指定独立输出目录。清理某块板使用 `./build.sh --board <板型> cleanall`。

首次准备基础工程时会检查 `patches/`，在固定的子模块源码上应用尚未合入上游的补丁。这会让 `git status` 显示 `kernel`、`l4re` 和 `l4mk` 有本地改动。若目标文件已有冲突修改，构建会保留文件并报告冲突。仅构建内核无需注册用户态包。

日常开发可复用同一个输出目录。检查单包时执行 `./build.sh --board virt --pkg klog --compile-only`，它只构建 klog 及其依赖。准备启动测试时，执行 `./build.sh --board virt --pkg klog` 会重链受影响的程序并打包。完整构建支持 `JOBS=12 ./build.sh --board virt all`，也可使用 `make -j12 BOARD=virt O=build all`。内核版本时间默认取内核提交时间，发布构建可用 `SOURCE_DATE_EPOCH` 和 `KBUILD_BUILD_VERSION` 指定时间和编号。

重复执行相同的构建命令时，构建器检查源码、工具、环境和输出目录记录，未变化时直接复用结果。`TURINGOS_FAST_BUILD=0` 可强制走完整 Make 依赖检查。独立实时验证入口为 `virt/rt-check`、`virt/rt-loop`、[同核优先级继承、预算与中断实验 `virt/rt-policy`](docs/architecture/rt-policy.md) 和实验台专用的 `bbb/bbb-rt-gpio`。使用 GPIO 镜像前请先读[实时验证与构建说明](docs/architecture/rt-validation.md)。

在双核 virt 上，`control-demo` 复用开发系统的全部服务，在 CPU 1 上持续运行模拟控制链。Shell 和普通应用在 CPU 0 上运行。默认的 `native-shell` 不启动模拟任务。用以下命令构建并执行带网络、磁盘和计算负载的两次启动测试。

```bash
ENTRY=control-demo ./build.sh --board virt all
python3 tests/qemu/ci_system_services.py --entry control-demo
```

交互运行可用 `./run_qemu_virt.sh --cfg control-demo --smp 2 --headless`。登录后输入 `run rtstat` 查看控制周期数与延迟。这里的测试使用虚拟机定时器，硬实时截止期需在目标板另行验证。

为 BeagleBone Black 构建时加 `--board bbb`：

```bash
./build.sh --board bbb           # BBB 全量构建
./build.sh --board bbb l4re      # 仅构建 BBB 的 L4Re
```

## QEMU 测试

**Virt 平台（推荐）** —— 功能最完整，含网络、ext4、显示、SMP：

```bash
./build.sh --board virt all          # 构建
./run_qemu_virt.sh                   # 启动 native-shell（默认，含网络）
./run_qemu_virt.sh --headless        # 通过串口操作，保留 ramfb 及 virtio 输入
./run_qemu_virt.sh --cfg cyclictest  # 启动指定配置
./run_qemu_virt.sh --help            # 查看全部选项（--gpu / --disk / --smp 等）
```

新建 virt 开发磁盘会写入初始账号 `root` / `12345678`。已有磁盘沿用 `/ext4/etc/shadow`；缺少有效凭据时登录关闭。需要初始化已有开发盘时，先关闭 QEMU，再用 `tools/run/seed_auth.sh --disk <镜像路径>` 写入凭据（会替换该盘的 shadow 文件）。i.MX6UL 无盘开发镜像显式启用内置账号。退出按 `Ctrl-A X`。

**LVGL 桌面（QEMU virt）**

启动上面的 `native-shell` 图形配置，在串口登录后输入：

```sh
run lvgl-desktop &
```

在 QEMU 图形窗口中单击左下角的「开始」打开菜单。桌面快捷方式也支持单击。窗口可拖动、最小化并从任务栏恢复。「显示属性」可切换壁纸，「退出桌面」关闭图形程序。桌面和 `lvgl-demo` 共用显示与输入设备，请一次运行其中一个。

**RPi4 平台**：

```bash
./run_qemu.sh            # 启动默认镜像
./run_qemu.sh <entry>    # 启动指定 entry
./run_qemu.sh --check    # 仅验证镜像结构，不启动 QEMU
./run_qemu.sh --timeout 5  # 设置超时（秒），0 为不限
```

> BBB (AM335x) 仅支持真机，使用 `--check` 可验证镜像结构。

## virt 镜像中的 Shell 和应用

在默认的 `native-shell` 启动项中，`cd`、`history`、`wait` 操作当前会话。`echo`、`cat`、`uname`、`info`、`clear` 和网络工具按名字从 ROM 启动，继承工作目录。独立程序可以用 `|`、`<`、`>`、`>>` 组合。不同进程共享 2 MiB 内存盘 `/tmp`，重启后清空。

```sh
ifconfig | cat >/tmp/network
cat /tmp/network
svc restart temp0
app install logger v1 /rom/exectest data
app run logger --caps /data/log
app install calc v1 /ext4/calc.wasm
app status calc
app run calc
```

`app install NAME VERSION FILE` 支持本架构 ELF 和导出 main 入口的 WASM，单文件上限为 4 MiB。安装新版本后，`app rollback NAME` 可以切回上一份通过校验的版本。可用 `sha256=HEX` 指定预期摘要。安装的 ELF 默认没有可选服务权限，可以显式授予 `net`、`tmp` 或 `data`。`data` 只挂载共享应用数据目录 `/data`，对应磁盘上的 `/ext4/data`。WASM 使用 WAMR 内置导入接口。

新程序在 Makefile 中加入 `REQUIRES_LIBS += task_io` 和 `LDFLAGS += -u task_io_init`，即可接入标准输入输出管道和 IPv4 TCP 客户端 socket。需要访问 ext4、共享 `/tmp` 或 `/data` 时，再加入 `ext4_client` 和 `-u ext4_client_module_init`。使用 `python3 -u tests/qemu/ci_system_services.py` 可在临时磁盘上运行两次启动的系统回归，宿主机需安装 QEMU、e2fsprogs 和 Python pexpect。

## 应用开发与显示支持

`pkg/devkit` 提供原生 ELF、WASM 和 LVGL 示例。开发者可以在仓库外编译原生应用，用工具生成带安装命令的 ext4 开发盘，再用 `./run_qemu_virt.sh --disk-image PATH` 运行。[应用开发指南](pkg/devkit/README.md)

| 目标 | 当前镜像的显示能力 |
| --- | --- |
| QEMU ARM virt | bootstrap 初始化 ramfb，`fb-drv` 把帧缓冲提供给 LVGL。可通过 GTK 或 VNC 查看画面。[virt 启动代码](pkg/bootstrap/server/src/platform/arm_virt.cc) · [图形启动配置](conf/profiles/bench/devkit-lvgl.cfg) |
| Raspberry Pi 4B | 默认入口启动串口 shell，未接入物理 HDMI 输出。[启动配置](conf/profiles/dev/rpi4-native-shell.cfg) |
| BeagleBone Black | 默认入口提供 GPIO、I²C 和 RTC，未启动板载显示服务。[启动配置](conf/profiles/dev/bbb-native-shell.cfg) |
| i.MX6UL | 默认入口启动串口 shell，未配置显示控制器或 HDMI 桥接器。[启动配置](conf/profiles/dev/imx6ul-native-shell.cfg) |

目前已在 QEMU 验证 LVGL 画面。仓库中这三个真机目标的默认镜像均未接通物理 HDMI 显示链路，也尚无接屏实测结果。

## 真机部署（BeagleBone Black）

1. 构建 BBB 镜像：

   ```bash
   ./build.sh --board bbb
   ```

2. 将 ELF 转换为 U-Boot 可引导的 uImage：

   ```bash
   arm-linux-gnueabihf-objcopy -O binary build/artifacts/bbb/bbb-native-shell/bootstrap.elf bootstrap.bin
   mkimage -A arm -T kernel -C none -a 0x80000000 -e 0x80000000 -d bootstrap.bin uImage
   ```

3. 将 `uImage` 复制到 SD 卡 FAT 分区。

4. 在 U-Boot 控制台中执行：

   ```
   fatload mmc 0 0x80000000 uImage
   bootm 0x80000000
   ```

## 启动项配置

各板的默认入口在 `conf/boards/` 中。`conf/products.json` 管理板型和构建根包，`conf/modules.list` 决定打包内容，Ned 脚本启动服务。详见 [docs/architecture/boot-entry-config.md](docs/architecture/boot-entry-config.md)。
