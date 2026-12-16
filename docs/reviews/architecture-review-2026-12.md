# TuringOS 系统架构、源码布局与构建评审

2026-12-15 · 主仓库 `5fba2ba` · Fiasco `8f4143045` · L4Re `b42e991d3` · l4mk `1ca6a1e8e`

> 以下是修改前的基线。后续修复、复测和未完成的硬件验收见[实时验证与构建说明](../architecture/rt-validation.md)。

## 决策摘要

**保留 Fiasco 和 L4Re。优先把一条实体板控制链做成可以独立构建、独立测量、可以解释最长响应时间的产品配置。** 当前微内核和用户态服务分离已经成立，开发镜像可以运行多类应用。硬实时承诺缺少目标板、截止期、干扰约束和最坏响应时间证据。高性能方面已经有基础 IPC 基准，业务数据路径仍存在同步串行化和小块传输，不能从空消息往返推算系统吞吐。

| 顺序 | 要解决的问题 | 完成标准 |
|---|---|---|
| P0 | 网络发送缓冲区可能提前复用，实时等待在资源紧张时可能失去超时语义 | 延迟设备完成和内存分配失败测试均得到预期结果，无静默覆盖、无限等待 |
| P0 | 开发应用与控制任务缺少可验证的资源边界 | 受限的调度、内存和内核对象分配权限覆盖整个启动链。后台满载时关键任务仍有足够资源 |
| P0 | 没有可验收的端到端时间合同 | 明确输入、输出、截止期、最大突发和故障条件。在目标硬件上完成分析与外部测量 |
| P1 | 包的依赖、镜像的内容、启动权限分散维护 | 单包可从空目录构建。产品清单可检查。相同输入反复打包得到相同字节 |
| P1 | 增量构建成本高，吞吐和长尾缺少系统性回归 | 分别跟踪构建耗时、业务吞吐、CPU 占用和最坏延迟。所有指标绑定板型及镜像 |

本次从源码重建并运行了 QEMU ARM virt 测试。BBB 的判断来自代码及已有板级配置。没有实体板测量，也没有预设业务截止期。下文把实测、静态判断和建议分别写明。

## 1. 先看测试实际证明了什么

使用 QEMU 4.2.1、`virt`、Cortex-A15、2 个 vCPU、48 MiB 内存。前两项分别启动专用镜像，未同时运行桌面或存储压力。数值是一次虚拟机观测，不能作为目标板的最坏执行时间。

| 测试 | 本次结果 | 解释 |
|---|---|---|
| [cyclictest](../../conf/profiles/bench/cyclictest.cfg) | 1 ms 周期、优先级 10、8 线程各 1,000 次。平均迟到 528.045 µs，最大 2,764.600 µs，合计跳过 509 个周期，其中 T4 跳过 472 个 | 8,000 是实际采样次数，跳过数另计。没有指定 CPU 分布，各线程独立确定起始相位。2 个 vCPU 不代表线程均衡分布 |
| [ipcbench](../../pkg/benchmark/ipcbench/src/ipcbench.cc) | 同核、跨核各 10,000 次。平均往返分别为 7.458 和 60.480 µs，最大为 180.304 和 407.104 µs | [回声端](../../pkg/benchmark/echo_pair.h#L43) 是同一地址空间内的 pthread，空消息经 IPC gate 往返。没有覆盖不同进程的地址空间切换、真实服务排队及数据复制 |
| [SMP 冒烟](../../tests/qemu/ci_smp_smoke.sh) | 3/3 轮通过。每轮 8 秒、3 个创建线程。子任务成功退出 442、424、452 次，跨核应答 40,351、45,422、35,999 次 | 证明这几轮完成了工作量。与长时间稳定性、最坏调度延迟分别验收 |
| [系统服务](../../tests/qemu/ci_system_services.py) | 临时磁盘两次启动通过，覆盖驱动重启、管道、网络回显、应用授权及回滚。宿主 [直方图测试](../../pkg/benchmark/tests/latency_stats_test.cc) 通过 | 首次网络回显受沙箱 socketpair 限制，经授权重跑通过。短报文回显不能验证设备延迟完成时的数据一致性 |

当前代码已经在工作线程内检查调度调用，以 KIP 时钟和绝对超时释放，并记录漏周期。[实现](../../pkg/benchmark/cyclictest/src/cyclictest.cc#L19) · [等待与调度](../../pkg/benchmark/bench_runtime.h#L37)。仍有三处会误导验收。

1. [返回值只检查 overruns](../../pkg/benchmark/cyclictest/src/cyclictest.cc#L73)。默认未传 `-b`，有漏周期也走成功分支。独立设置允许漏周期数和迟到阈值，CI 同时检查完成标记、有效样本数、漏周期和超限数，不能只检查虚拟机是否存活。
2. [直方图](../../pkg/benchmark/latency_stats.h#L14) 以 1 µs 分桶，末桶合并所有 ≥999 µs 的样本。本次 p99 和 p99.9 只能报告下界。保留最大值及最慢若干事件的时间戳、CPU、任务、队列深度和 IRQ 记录，避免在测量线程打印。
3. 增加同核和跨核的**跨进程**测试。分别测空 RPC、实际协议、不同载荷以及慢请求排在前面时的等待。将首调用、预热后稳态、满载、设备停顿分开报告。单独测时钟读取代价及分辨率。

## 2. 微内核边界与硬实时风险

### 2.1 调度权限、内存配额和实际启动链

virt 已将设备访问集中交给 io，再经 vbus 分发。独立 drvd 和进程专属服务入口值得保留。[启动拓扑](../../conf/profiles/dev/native-shell.cfg#L187) 和 [应用策略](../../pkg/services/spawn/server/src/app_policy.h#L18) 控制具名服务，但 [spawnd 的基础环境](../../pkg/services/spawn/server/src/app_model.cc#L195) 另外传下自身的 `scheduler`、`factory` 和 `mem_alloc`。当前启动配置没有按实时与普通应用区分这些能力。[Ned 默认值](../../l4re/ned/server/src/lua_exec.cc#L283) 也会沿用上层能力。只验证应用拿不到 netd 或 ext4，无法证明它的调度范围和资源消耗已经受限。

建议在 Ned 启动时分配控制任务及其专属驱动，普通程序走受限 spawnd。复用 [调度代理](../../l4re/moe/server/src/sched_proxy.cc#L175) 和 [带配额的子分配器](../../l4re/moe/server/src/alloc.cc#L141)，同时限制内核对象工厂。逐项验证实际优先级、可用 CPU、线程数、页数及对象上限。代理限制优先级和 CPU 范围，执行时间预算还需单独处理。先用静态准入、负载上限和核分区，仍有超额运行风险再引入预算机制。

板间权限也有差异。[BBB 配置](../../conf/profiles/dev/bbb-native-shell.cfg#L41) 直接给 shell 传入 sigma0 和合并的 GPIO、I²C 总线。建议把所需设备单独交给对应驱动，shell 只持有服务端点。对会发起 DMA 的设备另列内存访问范围、缓冲区生命周期和硬件隔离条件。

### 2.2 计时、抢占和阻塞

| 已核对的机制 | 对时限的影响和建议 |
|---|---|
| 本次 virt 为固定优先级、1,000 µs tick、默认时间片 10 tick、同步时钟开启、one-shot 关闭，JDB、断言及 lazy FPU 开启 | [调度配置](../../kernel/src/kern/arm/config-arm.cpp#L29) 和 [定时器](../../kernel/src/kern/arm/timer-arm-generic.cpp#L102) 决定周期超时处理。10 ms 是默认时间片，不能用它推断高优先级抢占延迟。外部 IRQ 也不必等一个 tick。对支持的平台实测周期模式与 one-shot，比较短周期迟到、定时器中断率和 CPU 开销，另测 FPU 首用及切换 |
| [超时队列](../../kernel/src/kern/timeout.cpp#L112) 桶内按时间扫描插入，过期时[逐个处理](../../kernel/src/kern/timeout.cpp#L330) | 需要限制同核定时器数量和同时到期数。测集中到期、跨核唤醒和最长关中断区。对本地修改过的 [schedule 路径](../../kernel/src/kern/context.cpp#L759) 保留重入、迁移及抢占窗口回归 |
| Fiasco 按[发送者优先级排队](../../kernel/src/kern/thread-ipc.cpp#L362)，满足[特定条件](../../kernel/src/kern/thread-ipc.cpp#L756)才直接切换和捐赠时间片 | 无法据此保证服务端已在处理的请求、跨核依赖和嵌套锁都能继承调用者优先级。用低优先级持锁、中优先级持续计算、高优先级调用的组合，测同核、跨核、嵌套 RPC 的阻塞 |
| [一般 RPC](../../l4re/l4sys/include/cxx/ipc_iface#L243) 默认使用 `L4_IPC_NEVER`。本次 virt 的 libc.a 和 libc_pthread.p.a 没查到 `pthread_mutexattr_setprotocol` 导出 | 关键接口显式传递剩余截止时间，定义迟到回复、取消与重复操作的语义。优先使用专用线程、单写者队列或有阻塞上界的锁。不能依赖本构建没有提供的 POSIX 优先级继承接口 |
| [定时互斥锁](../../l4re/libpthread/src/mutex.c#L141) 的 recursive、adaptive 分支走普通锁。其他分支调用的 [alt_timedlock](../../l4re/libpthread/src/spinlock.c#L433) 在等待节点不足时可能 malloc，失败后退回普通锁 | 若关键路径使用这些锁，超时承诺可能失效。先限制允许的锁类型，预留等待节点，分配失败显式报错。注入内存不足和长时间持锁，核对超时返回与资源回收 |
| [mlock 和 mlockall](../../l4re/libc_backends/lib/l4re_file/mmap.cc#L112) 仅返回成功 | 不能由返回值证明页已建立映射。区分初始化和稳态，预分配、预映射、预触栈及缓冲区，统计运行期缺页、Pager 等待、分配和栈高水位。未实现的锁页语义应显式报告 |

### 2.3 故障恢复

[devmgr](../../pkg/services/devmgr/server/main.cc#L44) 已有常驻探测和重启。当前[设备表](../../pkg/turingos-interfaces/include/device_table.h#L23) 只有 temp0 和 radio0。每轮末尾休眠 250 ms，探测发送和接收各设约 50 ms，超过 5 秒无响应后尝试停止，每 30 秒窗口最多尝试启动 3 次。探测串行执行，访问装载器的 RPC 还可能阻塞，5 秒阈值无法直接当作检测上界。协议有回应也不能说明设备数据仍在更新。

virt 的 [Ned 退出重启](../../conf/profiles/dev/native-shell.cfg#L27) 用在 authd、syslogd。netd、块设备和 ext4fs 需要各自的恢复协议。先测设备停顿、进程退出、进程存活但数据停止更新、旧连接在重启后继续调用。分别规定故障发现、输出进入预定状态、服务恢复的时间。控制任务不能等待整个重启过程。

## 3. 高性能路径上最值得先改的地方

### 网络发送有实质性正确性风险

[netd 的 virtio-net](../../pkg/services/netd/server/virtio_net.cc) 给发送队列只准备了一个 `tx_buf`。每次发送都复用这个地址。[源码第 238 行](../../pkg/services/netd/server/tx_ring.h) 对普通内存中的设备完成索引做空循环，没有超时。用本次 GCC 12.3.1 新编译的 ARM 对象反汇编，`net_output` 在偏移 `0xf0` 通知设备，`0x110` 读一次完成索引，`0x118` 条件存储，`0x11c` 直接返回。**生成代码没有等待设备完成的回跳。** 当设备异步消费时，下一包可能改写仍在使用的数据。尚未实测到坏包。

修复应按已提交、设备持有、完成回收管理每个描述符和独立缓冲区，使用适合 DMA 的可见性与内存顺序机制。队列满时施加背压，设备停顿时有界退出并完成复位后再回收。只加 volatile 仍缺少所有权、时序和错误恢复。验证延迟完成、连续不同内容报文、队列回绕、设备复位，检查序号、内容和 CPU 占用。

| 路径 | 当前代价 | 调整与验收 |
|---|---|---|
| [网络收包](../../pkg/services/netd/server/virtio_net.cc)和 [RPC 分发](../../pkg/services/netd/server/main.cc) | 空队列时休眠 10 ms。connect、recv、DNS、DHCP 和普通查询共享一个分发循环。主动连接与接入连接的接收超时分别设置为 2 s 和 20 ms，DHCP 续租可进入 8 s 的轮询流程 | 收包采用中断通知和有预算的批量处理。把慢操作移出分发线程，限制每客户端积压。并行跑慢连接、小请求及大流量，记录排队时间和每包 CPU 成本 |
| [网络会话](../../pkg/services/netd/server/main.cc) | 所有客户共用服务入口，句柄使用全局 fd 集合，缺少与客户端绑定的会话和退出回收边界 | 按客户或连接分配端点，明确关闭、进程退出、重连与配额语义。可参考 spawnd 的每任务入口 |
| [管道](../../pkg/runtime/clients/task-io/pipe.cc#L31)和 [TCP 客户端](../../pkg/runtime/clients/task-io/socket.cc#L33) | 每次最多 128 B，64 KiB 单方向至少 512 次数据 RPC。管道空或满时休眠 1 ms 重试。管道读写还与 ELF 加载共用 spawnd 分发线程 | 保留小控制消息。流式数据用预分配共享环、通知、显式背压和端点回收。分离进程管理与管道数据路径。测 128 B、4 KiB、64 KiB 三档以及并发启动进程时的尾延迟 |
| [ext4 写](../../pkg/services/filesystem/ext4/server/src/ext4_file_svr.cc#L134)与[块请求](../../pkg/services/filesystem/ext4/server/src/virtio_blockdev.cc#L91) | 单分发循环，写后刷新缓存。块请求共用缓冲区并同步等待，[通知等待](../../pkg/drivers/l4virtio/include/client/l4virtio#L268) 落到 [默认无限期 down](../../l4re/l4sys/include/semaphore#L89) | 隔离存储线程，限制未完成请求数并设计超时后的设备回收。区分缓存接收、同步完成和持久化语义，保留断电与重启一致性测试 |
| [日志](../../pkg/runtime/klog/lib/klog.cc#L122) | 发往 syslogd 的 IPC 已用零发送超时，但本地仍有格式化、互斥、控制台打印及无服务时的文件回退 | 实时线程写固定长度事件，后台格式化。记录溢出及丢日志数，验证磁盘或控制台停顿不会拉长控制周期 |

## 4. 源码布局与层次

主仓库跟踪的 `pkg/` 下有 61 个一级目录、73 个 Control 文件。6,789 个跟踪路径中有 3,824 个位于 `contrib/`，未展开 Git 子模块内部文件。目录数量本身影响有限，真正影响移植和增量构建的是下面几种耦合。

| 问题 | 实例 | 最小改动 |
|---|---|---|
| 公共接口仍从其他包私有路径引入 | [procfs/src/Makefile](../../pkg/runtime/procfs/src/Makefile#L10) 直接引用 spawn 和 devmgr 的 include。[procfs/Control](../../pkg/runtime/procfs/Control) 未声明转发头所需的 turingos-interfaces | 直接包含公开协议并声明依赖。把板级设备实例表从驱动监督器内部移出，procfs 通过公开接口查询运行状态，或共享生成的只读表 |
| 客户端、守护进程、第三方库共用构建单元 | [spawn/Control](../../pkg/services/spawn/Control) 同时提供 spawnd 与 task_io。[ext4/Control](../../pkg/services/filesystem/ext4/Control) 同时提供库、服务和客户端。独立 cyclictest 构建日志中出现 ext4fs 和 spawnd 链接，两者都没装入该镜像 | 先拆 task_io 和 ext4_client 的 Control。让基准只依赖其必要的运行库和接口，保留 shell 下的标准流支持 |
| 组件边界相互穿透 | [cat 编入 shell 服务端源文件](../../pkg/apps/native_shell/tools/Makefile#L5)，[非 virt 的 shell 又编入工具文件](../../pkg/apps/native_shell/server/src/Makefile#L27)。netd 的 1,308 行主文件同时负责 MMIO、DMA、协议栈、工具和 RPC | 提取设备客户端库，提供共享命令函数及薄入口。先把 netd 按设备、协议栈适配、会话、RPC 拆成源文件，再根据隔离收益决定是否跨进程 |
| 板型、场景与权限难以同时检查 | [板型](../../conf/boards/virt/board.conf)、[打包列表](../../conf/modules.list#L246)、[启动脚本](../../conf/profiles/dev/native-shell.cfg)、[应用授权](../../pkg/services/spawn/server/src/app_policy.h) 分散。根 defconfig 专属 RPi4。示例 VM、基准和产品混在一个列表 | 板型描述硬件，产品清单选择服务和策略，Ned 脚本实现启动。核对模块、服务、能力和设备的引用关系，示例入口独立维护 |
| 发布路径与测试入口不一致 | [新服务回归](../../tests/qemu/ci_system_services.py#L13) 支持 BUILD_OUT 和 artifacts，[旧脚本](../../tests/qemu/netd_verify.py#L18) 直接读 build/l4re_virt/images。运行脚本还允许回退到中间目录 | 提供一个镜像定位函数或命令。CI 只消费指定发布物，打印镜像 SHA-256。开发回退要显式提示 |
| 已实现、计划和历史材料混杂 | 已跟踪的 mcp2518fd、w25q64 只有空 Makefile。当前未跟踪的 ethercat、ptpv2 也只有空 Makefile。旧评估里相对睡眠和 devmgr 启动后退出的描述已过时 | 建立板级能力矩阵，区分计划、可编译、QEMU、真机功能、真机时限验收。历史评审保留基线，现状文档单独维护 |

### 建议的逻辑目录

下图是迁移目标。第一步先做包索引和依赖拆分，保留现有子模块路径、CLI 和已有包名。

```text
kernel/  l4re/  l4mk/              固定版本的基础工程
conf/
  boards/<board>/                 板级默认值、内核配置、设备资源
  profiles/{minimal,dev,rt,bench}/  服务清单、Ned 拓扑、权限与时间预算
  examples/                       上游示例和可选 VM
pkg/
  turingos-interfaces/            公共 IPC 协议与兼容性测试
  runtime/                        task_io、VFS 客户端和日志库
  services/                       进程、设备管理、认证、网络和存储服务
  drivers/                        总线、设备及板级适配
  apps/                           shell、命令、桌面和示例
  benchmark/  devkit/             目标端测试程序和 SDK
tools/{build,run}/                宿主构建与启动工具
tests/{host,qemu,hardware}/       跨组件验收，单元测试仍跟随组件
docs/{architecture,boards,reviews}/
```

[注册器](../../tools/build/build_packages.py#L9) 只检查 `pkg/X/Control` 和 `pkg/X/Y/Control`，短名解析也有[层级假设](../../build.sh#L220)。[l4mk 的包发现](../../l4mk/mk/pkgfind#L28) 遇到 Control 会停止向下搜索。移动前要建立稳定包名与源码路径的映射，检测重复名和遗漏，避免父目录 Control 遮住子包。第三方代码先记录来源、版本、补丁和更新方法，避免为统一外观直接搬动嵌套子模块。

## 5. 构建效率与可重复性

**增量判断已经能避免大量重编，日常检查仍偏慢。** 保留 GNU Make、L4Re 的 Control 图、现有并行机制和[实际链接依赖记录](../../conf/Makeconf.board)。目前证据支持先降低递归遍历成本和修正依赖，再评估是否值得更换底层执行器。

### 5.1 实测

Xeon W-2265，24 个逻辑 CPU，GNU Make 4.2.1，Arm GNU 12.3.1，`JOBS=12`，`virt/native-shell`，新建本地输出目录。冷构建指输出为空，工具链和源码已就绪，没有清空操作系统文件缓存。顺序运行，使用宿主单调时钟测墙钟时间。包数为日志中 `Building package` 的次数，编译和链接数按 `Compiling` 和 `Linking` 标记计，Fiasco 的 `Making` 和最终镜像合并另计。

| 传给 `./build.sh --board virt` 的参数 | 秒 | 包数 | 编译 / 链接 | 说明 |
|---|---:|---:|---:|---|
| `all`，空输出 | 151.83 | 85 | 7,824 / 115 | 约 8.7 秒到内核构建开始，内核阶段约 18.6 秒。镜像 13,146,939 字节 |
| `all`，无改动 | 17.36 | 85 | 0 / 0 | 仍调用镜像合并 |
| `--pkg klog --compile-only` | 9.97 | 31 | 0 / 0 | 无改动，仅检查 |
| `kernel` | 3.68 | — | — | 复用内核，含构建规则检查 |
| `l4re` | 11.86 | 85 | 0 / 0 | 无改动，不打包 |
| `collect` | 0.10 | — | 0 / 0 | 只检查并发布已有产物 |
| `--pkg klog --force --compile-only` | 10.68 | 31 | 2 / 1 | 强制重编同一份源码，另生成静态库 |
| `--pkg klog` | 14.19 | 85 | 0 / 4 | 上一步改变归档时间。重链 spawnd、lvgl-demo、lvgl-desktop、native_shell 并打包 |
| `all`，再次无改动 | 17.07 | 85 | 0 / 0 | 镜像哈希再次改变 |

**对照实验。** 在已具备完整依赖的输出树内直接进入生成的 `l4re_virt/pkg/klog` 目录执行 make，三次为 0.50、0.45、0.43 秒。用 `make --trace` 确认会进入 include、lib 和对象规则。这里跳过了顶层准备和传递依赖验证，不能当作等价构建或直接替代正常流程。9.97 秒和 10.68 秒很接近，说明优化编译器本身给这个小包带来的改善有限。

**可重复性。** 比较表中最后两行的发布 ELF，长度相同，只有 3 个字节不同。修改时间由 16:54:21 变为 16:54:38，序号从 3 变为 4。SHA-256 前 12 位分别为 `8e1686e0d767` 和 `897fa1f539cc`。[l4mk/Makefile](../../l4mk/Makefile#L735) 递增序号，[Image.pm](../../l4mk/tool/lib/L4/Image.pm#L685) 还记录本地时间、主机和用户。内核版本固定后整镜仍有这些变化。[现有回归](../../tests/host/ci_build_smoke.sh#L21) 会检查编译与重链，没有断言不变输入的最终 ELF 哈希。

### 5.2 优化顺序

1. **先修依赖正确性。** 单独从空目录构建 procfs 返回 2，报缺少 `l4/turingos/spawn_ipc.h`。同一目录先构建 turingos-interfaces，再编 procfs 通过。完整系统会经其他包安装该头，掩盖问题。把独立构建、公共头变动、静态库变动、依赖删除和板型切换纳入回归，确保局部结果与干净构建一致。
2. **减少热构建递归。** [project.mk](../../l4mk/mk/project.mk#L134) 维护包表和依赖图，并[逐包递归](../../l4mk/mk/project.mk#L158)。优先为配置与工具链已知的开发树增加快速检查。输入至少覆盖源码、生成头、依赖文件、实际链接归档、Control、构建规则、编译命令和工具链。缺少记录或发现增删文件时回到完整解析。用真实编辑和删除测试防止漏编。
3. **让镜像成为有输入依赖的目标。** [build.sh](../../build.sh#L279) 每次打包重新建临时目录，最终靠 cmp 发布。用模块内容、顺序、启动参数、Ned、设备文件、凭据输入摘要、打包工具及配置生成指纹。输入不变跳过合并，发布模式固定时间、序号等元数据，把宿主信息放在镜像外。用两个独立输出目录核对相同输入的完整 SHA-256。
4. **统一产品选择。** [build.sh 的 awk](../../build.sh#L232) 用注释提取板型和构建根，没有根列表时回退到全量。当前 29 个入口有 22 个带根列表，另 7 个为示例。Kconfig 多数开关只增加编译目标，不能自动决定装入和启动的内容。由一份结构化产品清单生成或校验根包、模块和启动引用，产品缺根应报错。三个实测基准的合并日志都将 sigma0 列为 mod01、mod03，核对[显式声明](../../conf/modules.list#L390)与自动注入，去重后做启动回归。
5. **优化冷构建和并发。** libc 与 libc-minimal 合计占 4,386 条编译记录，约 56%，比例不代表耗时。先统计各变体实际用时，再评估裁剪无用变体、缓存工具链与基础运行库。独立构建目录仍会写共享的 [l4mk/pkg 注册链接](../../tools/build/build_packages.py#L9)，板级锁仅覆盖各自输出目录。将注册表改为只读生成输入或在输出树隔离。避免 [init_sources](../../build.sh#L70) 为仅编内核要求准备 LVGL 和 lwext4 的所有源码。

建议第一轮性能目标采用同机同配置 5 次中位数，全量无改动低于 5 秒，已准备环境中单包无改动低于 2 秒。它们是开发效率目标。每次同时报告重编数、重链数、打包次数和产物一致性。

### 5.3 复测关键路径

以下命令在仓库根目录执行。单包失败复现应使用另一空输出树，避免其他包预先安装公共头。

```sh
export JOBS=12 BUILD_OUT="$(mktemp -d)" ENTRY=native-shell
/usr/bin/time -p ./build.sh --board virt all
cp "$BUILD_OUT/artifacts/virt/native-shell/bootstrap.elf" "$BUILD_OUT/before.elf"
/usr/bin/time -p ./build.sh --board virt all
sha256sum "$BUILD_OUT/before.elf" "$BUILD_OUT/artifacts/virt/native-shell/bootstrap.elf"
/usr/bin/time -p ./build.sh --board virt --pkg klog --compile-only

export BUILD_OUT="$(mktemp -d)"
# 基线在下一条命令报缺头文件，随后两条为对照
./build.sh --board virt --pkg procfs --compile-only
./build.sh --board virt --pkg turingos-interfaces --compile-only
./build.sh --board virt --pkg procfs --compile-only
```

用下面的命令复测运行时。专用基准输出结果后系统会继续运行，宿主 timeout 用来收尾，不能作为客体通过或失败的判据。应读完整的结果行和失败标记。

```sh
export JOBS=12 BUILD_OUT="$(mktemp -d)"
for entry in cyclictest ipcbench smp-spawn-bench-ci
do
  ENTRY="$entry" ./build.sh --board virt all || exit 1
done
images="$BUILD_OUT/artifacts/virt"
tests/qemu/ci_smp_smoke.sh --image "$images/smp-spawn-bench-ci/bootstrap.elf" -n 3
for entry in cyclictest ipcbench
do
  timeout 5s qemu-system-arm -M virt -cpu cortex-a15 -smp 2 -m 48M \
    -display none -serial stdio -no-reboot -nic none \
    -kernel "$images/$entry/bootstrap.elf" </dev/null
done
ENTRY=cyclictest ./build.sh --board virt --pkg netd --compile-only
arm-linux-gnueabihf-objdump -dC "$BUILD_OUT"/l4re_virt/pkg/netd/server/OBJ-*/main.o \
  | grep -A80 -m1 '^0.*<net_output'
```

## 6. 第一个产品里程碑

建议用 BBB 单核 GPIO 闭环做候选，依据是[已有 GPIO1 资源声明](../../conf/boards/bbb/bbb-hw.io#L15)，尚需验证引脚、中断路由和实际板卡。现有 AM335x 配置使用 [Timer1_1ms](../../kernel/src/kern/arm/bsp/omap/timer-arm-omap3.cpp#L39)，本地已有配置未开启同步时钟，KIP 每 tick [按调度粒度累加](../../kernel/src/kern/arm/timer-arm.cpp#L85)。[纳秒读取函数](../../kernel/src/kern/arm/32/kip-time.S#L119) 在该模式只把微秒值乘 1,000。应使用外部逻辑分析仪及校准过的高分辨率计数器测亚毫秒路径。不能把 virt 上的时钟实现直接套用到 BBB。

1. **确定一条路径。** 输入边沿 → IRQ 交付 → 专属用户态驱动 → 控制任务 → 输出边沿。写清最小到达间隔、允许突发、截止期 D、漏事件策略及输出故障状态。独立构建最小实时配置，开发版继续保留网络、图形、动态装载和文件系统。
2. **建立时间预算。** 按段列出释放抖动、执行时间上界、不可抢占区、锁与服务等待、设备完成时间和更高优先级干扰。对固定优先级单核任务迭代计算响应时间，分别处理嵌套服务和自挂起，明确哪些条件来自测量、哪些来自设计限制。再扩展到多核，单列 IPI、缓存、DMA 和内存带宽干扰。
3. **对照验证。** 空载、CPU 饱和、集中超时、IRQ 突发、板上实际可用的 I/O 压力和驱动故障分别测试。外部记录输入输出时间差，内部记录最慢样本对应的事件链。保留板卡版本、内核配置、镜像哈希、频率、时长和事件数。实测超界就回查模型，样本零超期仍需论证响应时间上界不超过 D。

进入下一阶段的条件是同一个构建产物同时通过功能、时间、故障和可重复构建检查。此后再决定哪些服务需要共享内存、独立核或新的内核机制。
