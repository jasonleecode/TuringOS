# TuringOS 实时系统开发路线图

2026-12-16 · 参照 QNX SDP 8.0 · 实验基线 `7cc7a98`

目标是在同一个 Fiasco / L4Re 系统中，让实时线程和普通应用共存。用户态服务在处理请求时保留调用者的实时性要求，驱动故障时有明确的响应，整条控制链的最坏耗时可以分析和验证。优先对齐可观察的行为与开发接口，保留 L4 的能力授权、地址空间和现有启动体系。暂不承诺 QNX 二进制兼容。

## 实施进度

开发顺序和可复现的验收场景见[当前待办](../todo.md)。[跨核设备服务实验](rt-service.md) 列出每项已实现的机制、测试和剩余范围。以下基线用于对照实验启动前的能力，P0 表格中的验收条件仍是完整目标。

## 当前仍阻塞硬实时验收的 P0

按产品控制链能否给出可验证的最坏响应时间判断。以下四项仍然开放。

| 范围 | 已验证 | 尚需完成 |
|---|---|---|
| IPC、锁与故障退出 | 双核消息继承、静态线程池、忙服务提权和撤销、pthread 交接与修复、线程对象丢失后拒绝重放并切换接收者 | 普通 L4 IPC 的继承与撤销。进程失联、服务重启和设备会话清理。逐请求关联排队、锁等待、设备等待与回复，量化最坏阻塞 |
| 前台 CPU 预算 | 实验内核在切换时记账，运行中耗尽时中断降级。已覆盖非协作负载和持锁继承，费用记到执行线程 | 实测目标板定时器和中断延迟上界。验证迁移、代客户执行和预算耗尽时整条阻塞链的最坏时延 |
| 关键路径内存与时间 | 对预算与设备服务线程分别检查预热后的 Pager 请求，限制了会话和锁表容量 | 其他线程、最深栈、运行期动态分配、缓存和总线干扰。按具体部署验证共享核心、绑定核心及 IRQ 路由，给出执行和阻塞上界 |
| 实体板 | BBB 控制镜像可构建，采集工具可识别合成记录的错误 | 固定产品时限和负载范围，在同一镜像上完成基线、压力和故障注入的板级测量，核对分析上界 |

[源码布局与工具迁移](source-layout.md)和 [P0 复测记录](rt-validation.md#本轮回归记录)分别维护。下表保留实验开始前的能力，避免将历史数据当作当前结论。

## 启动前的基线与关键差距

| 领域 | QNX 参考行为 | TuringOS 当前证据 |
|---|---|---|
| 调度与亲和性 | [按线程选择 FIFO、RR、Sporadic](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/kernel_SchedulingAlgorithms.html)，[允许跨核运行或绑定指定核心](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/multicore.html) | [control-demo](../../conf/profiles/dev/control-demo.cfg) 分核运行完整普通服务与控制链。[rt-policy](../../conf/profiles/bench/rt-policy.cfg) 用专门的计算负载制造同核竞争。尚需在完整系统中用同一组应用验证两种部署 |
| 同步 IPC | [按消息优先级处理请求](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/ipc_Priority_inheritance_messages.html)，服务忙时有[提权机制](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/ipc_Server_boost.html) | [rtmgr](../../pkg/services/rtmgr/server/policy.h) 依赖显式登记和静态服务目标。单核、最多 8 个受信任线程，普通 L4 IPC 不自动参与 |
| 同步和预算 | [互斥锁优先级继承](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/pthread_mutexattr_setprotocol.html)与 [Sporadic 高低优先级切换、预算补充](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/kernel_Sporadic_scheduling.html) | 实验支持 4 把托管锁，普通 pthread 锁尚未接入。1 ms 采样、固定窗口降级和协作等待已验证。10 ms 配额下单窗口总 CPU 峰值为 11–12 ms，包含降级后执行，尚缺高优先级执行时间的单独统计 |
| 用户态设备服务 | [资源管理器按路径接收标准文件操作](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.user_guide/topic/os_intro_RESMGR.html)，[中断由关联线程处理](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.getting_started/topic/s1_inter_Handling.html) | 已有 [devfs](../../pkg/runtime/devfs/lib/devfs.cc)、[设备登记表](../../pkg/turingos-interfaces/include/device_table.h)与[驱动监督](../../pkg/services/devmgr/server/main.cc)。虚拟 RTC 的 IRQ 已验证定向交付，其他设备及实体板仍需验证 |

## P0 · 跨进程调用链的完整验收条件

首个实验使用 `/dev/rtclock`。下一步要让真实用户态设备服务接受可控的延迟和故障注入。控制线程与普通客户端同时访问它，沿途经过真实 IPC、服务线程、互斥锁和设备完成事件。先在 QEMU 用可控事件源验证，再接入板上设备。现有 [rt-policy](rt-policy.md) 保留作对照。

| 顺序 | 工作与落点 | 验收条件 |
|---|---|---|
| 1 | 形成线程调度和 IPC 行为测试，补充带时间戳的内核或运行时事件。沿用 [benchmark](../../pkg/benchmark) 和[实时回归](../../tests/qemu/ci_realtime.py) | 按请求关联发送、排队、接收、阻塞、调度、回复和超时。能区分基础优先级、有效优先级、实际运行 CPU 和各段等待。报告事件丢失和跟踪开销 |
| 2 | 让 IPC 继承依据实际发送者、接收线程和等待队列生效。先检查 Fiasco 能提供哪些事件，必要时给内核补最小机制。保留策略和访问控制在用户态 | 高低优先级请求交替、服务正忙、多个接收线程、嵌套调用、跨核等待、取消和线程退出均可复现。超时回复不会误投下一个请求，普通客户端不能越过授权上限 |
| 3 | 将锁继承接入 pthread，统一 IPC 与锁的等待关系。处理多锁、多等待者、等待者退出、健壮锁持有者死亡与超时竞争 | 对真实 pthread 锁复现高→中间服务→低优先级持锁者。最高等待者退出后按其余依赖重新计算。验证循环依赖处理、无残留提权和无卡死 |
| 4 | 验证同优先级 FIFO、RR 和抢占行为。用调度切换记账区分前台、后台及代客户执行时间，定义预算补充及与继承冲突时的规则 | 分别报告高优先级执行、后台执行、超支和补充时刻。覆盖连续运行、频繁阻塞、持锁耗尽与跨核迁移。若产品要求绝对停机上限，单独设计强制限额 |
| 5 | 将 CPU 集合、子线程继承、IRQ 路由和优先级授权统一到[部署配置](../../conf/profiles/domains.lua)。补齐绝对超时、时钟精度、关键内存驻留与栈高水位检查 | 同一套应用能在单核共享、双核共享和双核绑定下运行。持续网络、磁盘和 IRQ 压力下记录每段最坏值，检查稳态缺页、动态分配、越权迁移和错投中断 |

**需要先明确的一项语义差异**　QNX 默认的消息继承允许服务线程收到低优先级请求时降级，回复后仍保持当前优先级，之后随消息或显式设置改变。[QNX 消息继承规则](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/ipc_Priority_inheritance_messages.html) 因此需要单独测试。实验管理器的 `send` 路径已区分消息优先级与临时提权。显式 `invoke_until` 在调用结束时撤销依赖。

## P1 · 让实际系统服务采用这些机制

- **资源管理器和事件通知**。在现有 VFS 与设备命名空间上提供公共服务库。先迁移 `temp0`，验证独立打开状态、权限、读写、设备控制、非阻塞 I/O、等待和关闭。参考 [QNX pulses](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/ipc_Pulses.html) 与[阻塞超时](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/t/timer_timeout.html)，规定队列满、事件合并与客户端失联的行为。
- **慢请求隔离**。[netd](../../pkg/services/netd/server/main.cc) 的主动连接路径包含同步连接和最长 2 秒的接收等待。将设备等待移出共享分发线程，限制队列和工作线程数。用一个慢连接和一个高优先级请求同时验证，随后覆盖存储、日志和其他驱动。
- **故障恢复**。从已有驱动探测与限次重启扩展到请求中断、服务重连、旧句柄失效和状态恢复。注入卡死、崩溃、连续重启，分别测量故障发现、输出转入预定状态、服务恢复的时间。禁止重放过期控制动作。
- **开发与构建**。让 [产品清单](../../conf/products.json)、启动模块和权限表接受一致性检查，按用途区分公共接口、系统服务、板级代码与测试。将单包冷构建、接口变更重链、无改动构建、镜像一致性、IPC 尾延迟和普通应用吞吐纳入同一版本报告。

## 实体板验收 · 与 P0 并行准备

按 [BBB 验收流程](rt-validation.md#bbb-实验台的时间合同) 准备硬件、板卡版本、镜像摘要、仪器误差、外部边沿与串口记录。当前 10 ms 周期、2 ms 截止期、1,000 次输入是实验参数。先在相同硬件和镜像上完成基线、最大允许干扰和故障注入，再核对执行时间、阻塞、IRQ 和总线干扰上界。采样最大值和模型推导上界分开报告。没有实体板数据时保持待验证状态。

## P2 · 在时限和恢复路径明确后扩展

按产品需要补齐 POSIX 兼容矩阵、SDK 和 BSP，扩展多核与不同板型的压力测试。若首个产品面向工业控制，再以 PTP 时间同步和 EtherCAT 周期通信验证真实负载。每项功能都沿用上面的时限、资源、故障和构建验收方法。
