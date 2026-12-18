# 启动配置参考

TuringOS 使用 L4Re 的 `modules.list` 机制管理启动项。virt 的开发配置默认启动 `native-shell`。

## 文件位置

| 文件 | 作用 |
|------|------|
| `conf/products.json` | 产品名称、适用板型、场景和构建根包 |
| `conf/modules.list` | 公共启动参数和各场景模块清单的 include 入口 |
| [`conf/profiles/domains.lua`](../../conf/profiles/domains.lua) | 各板 Shell、应用装载器、驱动装载器和控制任务共用的资源配置 |
| `conf/profiles/rt/` | 独立实时产品的模块清单和 Ned 拓扑 |
| `conf/examples/modules.list` | 需额外资源的上游示例，独立供 l4mk 使用 |
| `conf/profiles/<profile>/*.cfg` | Ned/Lua 启动脚本，描述进程拓扑和 capability 分配 |
| `conf/boards/<board>/board.conf` | 板型、内核模板、L4Re 平台和 shell 入口 |
| `pkg/turingos-interfaces/include/` | 独立导出的用户态 IPC 协议头 |

## 常用启动项

| 入口 | 用途 |
|------|------|
| `native-shell` | QEMU virt 开发系统 |
| `control-demo`、`control-shared` | [双核 virt 同时运行控制任务与开发系统](architecture.md)，控制线程分别使用 CPU 1 和 CPU 0，支持 `run rtstat` |
| `control-recovery` | [整机故障注入](rt-validation.md#整机故障注入)，驱动会自动退出两次，双核 virt |
| `bbb-native-shell` | BBB 串口系统，默认使用板载 eMMC 的 [TURINGDATA 分区](../boards/beaglebone_black.md#持久化数据分区)，登录凭据在 ROM 中 |
| `bbb-sd-shell` | BBB 串口系统，使用 microSD 上的 TURINGDATA 分区，保留相同的 RTC、认证和日志服务 |
| `rt-check` | virt 锁超时、池耗尽和周期唤醒检查 |
| `rt-loop` | virt 控制进程、定时输入进程和后台负载 |
| `rt-policy` | [同核优先级继承、采样预算与 IRQ 路由](rt-policy.md)，双核 virt |
| `rt-affinity` | 双核 virt，PL031 中断固定到 CPU 0，负载固定到 CPU 1 |
| `rt-service` | [实验内核预算、跨核服务、锁和故障恢复](rt-service.md)，双核 virt |
| `bbb-rt-gpio` | [专用实验台的 IRQ 闭环](rt-validation.md)，会改变 GPIO1 引脚方向 |
| `bbb-rt-stress` | [专用压力实验](../boards/bbb-rt.md)，独占 EDMA、PRU0、SRAM 页和 WDT1，可复位整板 |
| `imx6ul-native-shell` | i.MX6UL 无盘开发系统 |
| `rpi4-native-shell` | Raspberry Pi 4 串口系统 |
| `minimal` | 关闭可选产品包后的最小 Ned 系统 |
| `smp-spawn-bench-ci` | 双核调度回归测试 |

完整列表见[产品清单](../../conf/products.json)。板型决定默认 shell 入口。产品配置与驱动配置保存在相同的板级 `.kconfig` 中。BBB 和 RPi4 的串口登录由 authd 验证。打包前将设备的凭据文件放入 `$BUILD_OUT/credentials/<板型>/board-shadow`（默认输出根为 `build`）。每行格式为 `user:salt_hex:hash_hex`，hash 为 SHA-256(salt 字节 + 密码字节)。构建会将哈希文件嵌入 ROM，未配置时镜像中的账号列表为空。i.MX6UL 的无盘开发入口显式开启开发账号。设置 `ENTRY=lvgl-demo` 等值可选择其他入口。

## modules.list 语法

```
default-entry <名称>          # 默认构建的入口

entry <名称>
roottask moe --init=rom/<程序>   # 直接启动单个程序
module l4re
module <程序>
```

或使用 Ned 脚本启动多进程：

```
entry <名称>
roottask moe rom/<脚本>.cfg
module l4re
module ned
module <脚本>.cfg
module <程序1>
module <程序2>
```

### 模块选项

```
module[uncompress] vmlinuz          # 加载前解压
module[fname=virt.dtb] dtb/x.dtb   # 重命名
module[arch=arm64] binary           # 仅特定架构
```

### 复用已有产品

`control-demo`、`control-shared` 和 `native-shell` 都采用 `dev` 构建配置，引用 `module-group virt-services`。公共组须在引用前定义，组内只列普通 `module`。两个控制入口都通过 `"extends": "native-shell"` 继承构建根包，另声明 `rtmgr` 和 `benchmark/rt-loop`。检查器只允许同板型、同配置的一层继承，并检查基础模块是否完整。启动时 [control-shared.cfg](../../conf/profiles/dev/control-shared.cfg) 复用完整控制配置，只改变控制线程的 CPU。

温度驱动放在公共组之外，便于 [control-recovery.cfg](../../conf/profiles/dev/control-recovery.cfg) 对应的模块表通过 `module[fname=...]` 将测试版驱动、管理器和控制程序映射到相同的 ROM 名称。该入口使用单独的 [benchmark/rt-recovery](../../pkg/benchmark/rt-recovery) 构建目标。其他开发入口打包普通驱动。

进程权限由 Ned 脚本分配。构建根包继承只影响编译依赖。两个入口通过不同启动参数选择 CPU 分配和状态页权限，复用同一个 `native-shell.cfg`。

## 添加新程序的流程

1. 在 `pkg/` 中声明包及其 `Control` 依赖。跨服务的协议头由 `turingos-interfaces` 导出。
2. 在 `conf/profiles/<profile>/modules.list` 的入口内添加 `module <二进制名>`，并将提供该二进制的包路径加入 `conf/products.json` 里对应的 `packages` 数组。L4Re 自动补齐传递依赖。
3. 如需在开机时启动服务，在对应 `.cfg` 中分配 capability 并启动。
4. 使用 `python3 tools/build/products.py` 检查板型、根包、模块重复和脚本中的字面量 ROM 引用。可选 Kconfig 包只添加到 dev 构建。自己拼接的 Lua 路径和运行时请求仍需启动验证。
5. 使用 `ENTRY=<入口> ./build.sh --board <板型> all` 构建。SMP 冒烟脚本默认使用临时空目录构建专用入口；已有镜像可用 `--image <路径>` 显式测试。

## Ned 启动脚本示例

多驱动场景（`conf/profiles/dev/my-system.cfg`）：

```lua
local L4 = require("L4");

local svc_ch = L4.default_loader:new_channel();

L4.default_loader:start({
  caps = { svc = svc_ch:svr(), icu = L4.Env.icu, io = L4.Env.io },
  log  = { "DRV", "green" }
}, "rom/my_driver");

L4.default_loader:start({
  caps = { svc = svc_ch },
  log  = { "APP", "cyan" }
}, "rom/my_app");
```
