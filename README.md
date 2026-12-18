# TuringOS

**TuringOS 的目标是构建一个开源、微内核、硬实时、高性能、安全的操作系统。**

TuringOS 基于 [Fiasco 微内核和 L4Re](https://l4re.org/)，让实时控制任务、普通应用和图形桌面在同一系统中运行。部署时可以按线程分配优先级和 CPU。

[文档导航](docs/README.md) · [系统架构](docs/architecture/architecture.md) · [源码与构建](docs/architecture/source-layout.md) · [当前优先级](docs/todo.md) · [验证记录](docs/architecture/rt-validation.md)

## 项目目标

| 目标 | 如何落实 |
|---|---|
| 开源 | 公开源码、构建脚本、设计决策和测试方法，让开发者能够复现结果、审查实现并参与改进。 |
| 微内核 | 内核负责调度、IPC、中断和地址空间等基础机制。驱动、网络和文件系统运行在用户态，故障尽量限制在服务进程内。 |
| 硬实时 | 为关键任务明确截止期，在指定硬件和负载下分析最坏响应时间，并用外部测量和故障注入验证。 |
| 高性能 | 同时衡量 IPC 延迟、调度开销和应用吞吐量，关注系统高负载时最慢的请求。 |
| 安全 | 按最小权限分配通信端点、设备访问权和资源配额，验证越权访问被拒绝、服务失效后权限可撤销。 |

## 在 QEMU 启动并打开桌面

推荐先用 ARM virt。以下命令在仓库根目录执行。需要 ARMv7 交叉编译器、GNU Make 4+、Python 3、Perl、`qemu-system-arm`、`qemu-img` 和 e2fsprogs。图形窗口依赖 QEMU 的 GTK 支持。

```sh
git submodule update --init --recursive
ENTRY=native-shell ./build.sh --board virt all
./run_qemu_virt.sh --cfg native-shell --gtk
```

1. 在**启动 QEMU 的终端**等待 `login:`。新建的开发盘使用 `root` 和 `12345678`。已有磁盘使用盘内凭据。
2. 在 `root@turingos:~#` 后输入以下命令。末尾的 `&` 让 Shell 保持可用。

   ```sh
   run lvgl-desktop &
   ```

3. 在 **QEMU 图形窗口**中打开左下角的「开始」菜单，选择「退出桌面」可关闭桌面进程。

仅用串口时，改用 `./run_qemu_virt.sh --cfg native-shell --headless`。远程显示、开发盘、网络参数和登录排障见 [QEMU 指南](docs/boards/qemu_setup.md)。启动应用、管道和后台任务见 [Shell 指南](docs/shell_guide.md)。

默认启动日志显示硬件和服务初始化摘要。排查引导问题时，运行 `./run_qemu_virt.sh --verbose-boot` 查看[详细启动日志](docs/boards/qemu_setup.md#启动日志)，无需重新编译。

<details>
<summary>项目截图</summary>

<img width="731" height="837" alt="TuringOS 项目截图" src="https://github.com/user-attachments/assets/edbfe07f-9838-4da2-aceb-39474c17de3c" />

</details>

## 选择启动入口

构建时用 `ENTRY` 指定镜像，运行时用 `--cfg` 选择同名入口。切换入口前需要先构建对应镜像。

| 想做什么 | virt 入口 | 启动后看什么 |
|---|---|---|
| 使用 Shell、桌面、网络和 ext4 | [`native-shell`](conf/profiles/dev/native-shell.cfg) | 登录后执行 `help`、`ifconfig` 或 `run lvgl-desktop &` |
| 对照控制线程分核与同核运行 | [`control-demo` 与 `control-shared`](docs/architecture/architecture.md) | 登录后执行 `run rtstat`，查看响应时间、传感器状态和输出 |
| 验证锁、周期唤醒和控制 IPC | [`rt-check`、`rt-loop`](docs/architecture/rt-validation.md) | 自动输出测试结果 |
| 验证中断亲和性与负载隔离 | [`rt-affinity`](tests/qemu/ci_affinity.py) | 对照 `rt-policy` 检查两个 CPU 的 GIC 确认记录 |
| 复现同核优先级反转 | [`rt-policy`](docs/architecture/rt-policy.md) | 检查继承、协作预算和中断路由 |
| 验证内核预算、跨核继承和线程故障恢复 | [`rt-service`](docs/architecture/rt-service.md) | 检查 `RT_STALL`、`RT_CHAIN`、`RT_KERNEL_BUDGET` 和 `RT_POOL` |
| 测试客户端失联和温度驱动进程重启 | [`control-recovery`](docs/architecture/rt-validation.md#整机故障注入) | 仅用于实验。注入客户端退出、两代驱动退出、管理器退出和卡死，检查恢复与稳态开销 |

`control-demo` 在 CPU 1 运行输入与控制线程，`control-shared` 让两者与普通应用共享 CPU 0。两个入口使用同一个开发内核和 CPU 0 上的 `temp0` 驱动。QEMU 中的温度值和控制输出均为模拟数据。可执行 `svc restart temp0`，再用 `run rtstat` 查看新实例和旧句柄拒绝次数。独立实时实验镜像自动执行测试，没有交互式 Shell 或桌面。

```sh
ENTRY=control-demo ./build.sh --board virt all
./run_qemu_virt.sh --cfg control-demo --smp 2 --headless
```

**实时能力边界**　virt 的 `control-demo`、`control-shared`、`control-recovery` 和 `rt-service` 启用实验内核。内核按前台 CPU 时间扣减额度，耗尽后降至后台。控制入口还验证同步 IPC 提权和服务恢复。`run rtstat` 查看控制状态，`run rtstat --device` 测试只读 `/dev/temp0`。QEMU 结果用于功能回归，实体板的最坏响应时间和干扰范围仍待测量。

## 目标板和工具链

| 目标 | `--board` | 开发入口 | 运行与验证 |
|---|---|---|---|
| QEMU ARM virt，Cortex-A15 | `virt` | `native-shell` | [GTK、VNC 或串口](docs/boards/qemu_setup.md) |
| Raspberry Pi 4B，AArch64 | `rpi4` | `rpi4-native-shell` | `./run_qemu.sh --board rpi4 --check` 检查 ELF，模拟器需要 `raspi4b` 机型 |
| BeagleBone Black，AM335x | `bbb` | `bbb-native-shell`（eMMC）、`bbb-sd-shell`（microSD） | [构建与持久化分区](docs/boards/beaglebone_black.md) · [实时内核与硬件验收](docs/boards/bbb-rt.md)，仅真机运行 |
| i.MX6UL，Cortex-A7 | `imx6ul` | `imx6ul-native-shell` | `./run_qemu_imx6ul.sh`，QEMU 机型为 `mcimx6ul-evk` |

`./build.sh` 省略板型时默认选择 `rpi4`。ARMv7 使用 `arm-linux-gnueabihf-` 或脚本检测到的 Arm GNU 12.3 工具链。AArch64 优先使用 `aarch64-elf-`，也支持 `aarch64-linux-gnu-`。可用 `CROSS_COMPILE` 指定其他工具链前缀。BBB 和 RPi4 需要在打包前准备[串口登录凭据](docs/architecture/boot-entry-config.md)。这三种实体板的默认入口均未接入物理 HDMI 显示。

## 日常开发

```sh
./build.sh --list-packages
./build.sh --board virt --pkg klog --compile-only
ENTRY=native-shell ./build.sh --board virt --pkg klog
JOBS=12 ./build.sh --board virt all
```

`--compile-only` 只构建包和依赖。省略此选项会重链受影响的程序并打包。发布镜像位于 `build/artifacts/<板型>/<入口>/bootstrap.elf`。使用自定义输出目录时，在构建和运行前统一设置 `BUILD_OUT`。

| 位置 | 内容 |
|---|---|
| `kernel/`、`l4re/`、`l4mk/`、[`patches/`](patches/) | 固定版本的微内核、运行时、构建工具和本地补丁 |
| [`pkg/`](pkg/) | 公共协议、基础库、服务、驱动、应用、基准与 [SDK](pkg/devkit/README.md) |
| [`conf/`](conf/) | [产品清单](conf/products.json)、板级配置、模块清单和启动脚本 |
| [`tools/`](tools/)、[`tests/`](tests/) | 构建和启动工具、主机测试、QEMU 回归与实体板采集 |
| [`docs/`](docs/README.md) | 使用指南、架构、路线图、设计与评审记录 |

首次构建会将本地补丁应用到固定版本的子模块。`git status` 可能因此显示子模块有改动。配置、增量构建和清理见[构建说明](docs/architecture/source-layout.md)，增加入口见[启动配置](docs/architecture/boot-entry-config.md)。

## 运行测试

```sh
# 主机策略、产品清单、源码布局和采集工具
tests/host/ci_rt_host.sh

# 构建五个独立实验镜像并运行双核 QEMU 回归
for entry in rt-check rt-loop rt-policy rt-affinity rt-service; do
    ENTRY="$entry" ./build.sh --board virt all || exit 1
done
python3 tests/qemu/ci_realtime.py
python3 tests/qemu/ci_affinity.py

# 在完整服务镜像中注入故障，使用模拟温度设备
ENTRY=control-recovery ./build.sh --board virt all
python3 tests/qemu/ci_recovery.py
```

完整开发系统的回归需要先构建 `native-shell`，并安装 Python 的 `pexpect`。执行 `python3 tests/qemu/ci_system_services.py` 会在临时磁盘上启动两次。更多测试和实体板采集步骤见[验证指南](docs/architecture/rt-validation.md)。
