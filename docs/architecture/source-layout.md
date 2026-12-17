# 源码布局与构建

[架构评审](../reviews/architecture-review-2026-12.md#4-源码布局与层次)中的目录方案已落地。开发时按职责定位源码。构建、依赖图和既有输出继续使用稳定包名。

## 查找代码

| 职责 | 目录 | 典型构建名 |
|---|---|---|
| 引导和公共协议 | `pkg/bootstrap`、`pkg/turingos-interfaces` | `bootstrap`、`turingos-interfaces` |
| 客户端与基础库 | `pkg/runtime/clients`、`pkg/runtime/devfs`、`pkg/runtime/klog` | `runtime/task-io`、`devfs`、`klog` |
| 进程、设备、实时、网络和存储服务 | `pkg/services` | `spawn`、`devmgr`、`rtmgr`、`netd`、`filesystem/ext4` |
| 设备和总线 | `pkg/drivers` | `io/io`、`rtc`、`fb-drv` |
| 应用、桌面和命令 | `pkg/apps` | `native_shell`、`lvgl/desktop`、`net-cluster` |
| 基准、目标端实验与 SDK | `pkg/benchmark`、`pkg/devkit` | `benchmark/rt-service`、`devkit/app` |

```sh
./build.sh --list-packages
./build.sh --board virt --pkg services/rtmgr --compile-only
./build.sh --board virt --pkg rtmgr --compile-only
ENTRY=rt-service ./build.sh --board virt all
./run_qemu_virt.sh --cfg rt-service --smp 2 --headless --no-net
```

后两个单包命令共用 `l4re_virt/pkg/rtmgr`。完整包名优先，短名需唯一。产品清单与 Makefile 中的 `$(L4DIR)/pkg` 继续使用构建名。[包索引](../../tools/build/build_packages.py)根据 Control 文件登记包，在目录锁内更新 `l4mk/pkg` 中的相对链接。[Make 路径规则](../../conf/Makeconf.layout)处理递归 make 解析符号链接后得到的物理目录。更改层次时同步检查这两个方向的映射。

既有输出目录可以原地使用。首次运行会准备基础补丁、迁移旧链接并重新检查依赖。内核、L4Re 和 l4mk 保留上游提交。lwext4 与 LVGL 也保留 [.gitmodules](../../.gitmodules) 的原始检出地址。服务和应用目录中的相对链接引用同一份源码。不要将上游检出目录再次注册为包。

## 板级和产品配置

- `conf/boards/<board>/board.conf` 选择架构、内核模板、平台和默认入口。设备资源文件放在对应板目录，RPi4 的默认配置在 `conf/boards/rpi4/defconfig`。
- [产品清单](../../conf/products.json)关联板型、场景和构建根包。[公共启动参数](../../conf/modules.list)包含四份独立的模块清单。每份清单和本场景的 Ned 脚本放在一起。共用的权限配置在 [domains.lua](../../conf/profiles/domains.lua)。
- `minimal` 用于最小启动，`dev` 用于开发系统，`rt` 用于独立控制路径，`bench` 用于基准和实验。分类决定镜像内容，调度仍以线程为单位。两个控制入口 `control-demo`、`control-shared` 属于 dev，`rt-service` 属于 bench。
- [配置校验](../../tools/build/products.py)和打包使用同一份资源搜索路径，依次查当前板、当前场景、共享配置与上游示例。BBB 和 RPi4 可通过 `$BUILD_OUT/credentials/<board>/board-shadow` 覆盖空凭据文件。

## 配置和增量构建

从仓库根目录运行 `./build.sh`。GNU Make 4+、Python 3.8+ 和 Perl 用于构建。交互配置还需 flex 和 bison。macOS 上安装 GNU Make 后脚本会优先使用 `gmake`。

| 目的 | 命令 |
|---|---|
| 交互配置 | `./build.sh --board virt menuconfig` |
| 构建内核或用户态 | `./build.sh --board virt kernel` 或 `./build.sh --board virt l4re` |
| 增量检查内核和入口依赖后打包 | `ENTRY=native-shell ./build.sh --board virt bootstrap` |
| 限制并行度 | `JOBS=12 ./build.sh --board virt all` 或 `make -j12 BOARD=virt O=build all` |
| 只检查单包及依赖 | `./build.sh --board virt --pkg klog --compile-only` |
| 重链受影响程序并打包 | `ENTRY=native-shell ./build.sh --board virt --pkg klog` |
| 冷构建与增量回归 | `tests/host/ci_build_smoke.sh`，使用独立测试目录 |

`allnoconfig` 关闭可选产品包。关闭 `PKG_NATIVE_SHELL` 后默认生成 `minimal`，仍可用 `ENTRY` 指定其他入口。内核、用户态和发布文件按板型隔离。`control-demo`、`control-shared`、`control-recovery` 与 `rt-service` 另用 `kernel_virt_service` 目录构建实验内核。BBB 的 `bbb-rt-gpio` 和 `bbb-rt-stress` 在 `kernel_arm_service` 启用 AM335x 单次比较定时器。各入口在独立目录发布 `fiasco`、`bootstrap.elf` 和 `manifest.json`。单独构建实验内核写入 `kernels/rt/fiasco`，保留已发布的镜像组合。测试版管理器与驱动通过 Make 的 `vpath` 复用源文件，目标文件保存在独立的构建目录。

[发布清单](../../tools/build/manifest.py)记录板型、入口、编译器、仓库版本、两个配置摘要及镜像内各模块的 SHA-256。构建标识由清单元数据和标识字段置零时的镜像共同计算。引导程序打印该标识。打包后另存最终 ELF 摘要。重新执行 `collect` 时，如果内核、配置或镜像与清单不符，构建器拒绝发布。归档或复制时保留整个入口目录。摘要用于核对产物一致性，不提供签名认证。

重复执行相同命令时，构建器核对源码、工具、环境和输出记录。设置 `TURINGOS_FAST_BUILD=0` 可强制执行完整的 Make 依赖检查。内核版本时间默认取内核提交时间，可用 `SOURCE_DATE_EPOCH` 和 `KBUILD_BUILD_VERSION` 指定时间和编号。

`./build.sh --board virt clean` 清理该板的构建产物和发布镜像。`cleanall` 还会移除对应内核、L4Re 构建目录和板级缓存。需要保留当前配置时，可为新构建设置独立的 `BUILD_OUT`。

## 迁移脚本

仓库根部的 `build.sh`、`run_qemu*.sh` 和 Makefile 仍然可用。直接调用旧工具路径的脚本需更新。

| 原入口 | 当前入口 |
|---|---|
| `tools/products.py` | `tools/build/products.py` |
| `tools/seed_auth.sh` | `tools/run/seed_auth.sh` |
| `tools/ci_rt_host.sh`、`tools/ci_build_smoke.sh` | `tests/host/` 下的同名脚本 |
| `tools/ci_realtime.py`、`tools/ci_system_services.py`、`tools/ci_smp_smoke.sh` | `tests/qemu/` 下的同名脚本 |
| `tools/check_gpio.py`、`tools/rt_response.py` | `tests/hardware/` 下的同名脚本 |

将跨组件测试放到 `tests/`，单组件测试留在包内。新增包后先运行 `tests/host/ci_rt_host.sh`，检查包遗漏、重名、目录遮蔽、别名、旧链接升级和板型资源隔离。构建和启动回归见[验证说明](rt-validation.md#构建与自动回归)。
