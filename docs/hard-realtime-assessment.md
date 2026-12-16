# TuringOS 硬实时能力评估

评估基线为主仓库 `4835607` 及其固定的 Fiasco、L4Re 子模块。TuringOS 已具备固定优先级调度、跨地址空间 IPC 和独立驱动进程。要在指定板卡上承诺硬实时，仍需给出一条业务链从外部事件到输出的最长响应时间，并写清这个上界依赖的负载和硬件条件。

QNX 的两个参照点是优先级驱动的抢占，以及服务线程处理消息时的优先级继承。对 TuringOS，验收要覆盖高优先级任务所依赖的服务端、驱动和锁，因为客户端可能在这些位置阻塞。[QNX 调度说明](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/overview_PRIOR.html) · [QNX 消息优先级继承](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/ipc_Priority_inheritance_messages.html)

## 差距与优先级

| 优先级 | 能力 | 基线证据 | 建议验收条件 |
| --- | --- | --- | --- |
| P0 | 目标板端到端时限 | 已有 cyclictest、同核和跨核 IPC 基准、SMP 冒烟。项目曾在 QEMU 双核八线程下观测到最大唤醒延迟 3099.136 µs。该数字只描述当次虚拟机测试。 | 选定实体板、外部事件、输出动作、截止期和负载范围，记录整条链的响应时间、超期次数和最慢样本。[测量记录](todo.md) · [现有基准](../pkg/benchmark) |
| P0 | 周期释放与测量可信度 | 本地 virt 和 i.MX6UL 内核构建均启用固定优先级，调度 tick 为 1000 µs，one-shot 关闭。当前 cyclictest 每轮相对睡眠，晚醒会推迟后续周期；工作线程创建后才设置优先级，调用结果也未检查。 | 使用单调时钟和绝对释放时间；确认优先级设置成功后再采样，单独记录迟到和漏周期。外部 IRQ 响应另行测量。[cyclictest 实现](../pkg/benchmark/cyclictest/src/cyclictest.cc) · [L4Re 绝对时间睡眠](https://github.com/jasonleecode/l4re-core/blob/8a77f9760e5a6a60ed16b564d93fac72b69a95e0/libc_backends/lib/l4re/lib/clock_nanosleep.c#L29) |
| P0 | 跨 IPC、锁和驱动的阻塞上界 | Fiasco 按发送者优先级排队，并在特定条件下捐赠时间片。嵌套调用、跨核调用及服务器已被慢请求占用时，需要分别分析。netd 共用 RPC 分发循环，主动 TCP 连接和接入连接的接收超时分别设为 2 s 和 20 ms。 | 用高、中、低三个优先级复现竞争，分别测服务排队、锁等待和设备等待。对关键链上的共享服务给出最长占用时间，或为关键请求提供独立执行路径。[Fiasco IPC](https://github.com/jasonleecode/fiasco/blob/1435766ff8fbe5a454b3b9f039f6b6a8bc85dfc8/src/kern/thread-ipc.cpp#L757) · [netd](../pkg/services/netd/server/main.cc) |
| P0 | 关键路径内存确定性 | 当前 L4Re libc 后端的 `mlockall()` 直接返回成功，锁定逻辑仍在注释中。应用即使检查返回值，也不能据此判定代码、栈和缓冲区已就绪。 | 在线程进入实时阶段前完成分配、映射和预触页，覆盖最大栈深与缓冲区使用量；运行中跟踪缺页、Pager 等待和动态分配。[mlockall 实现](https://github.com/jasonleecode/l4re-core/blob/8a77f9760e5a6a60ed16b564d93fac72b69a95e0/libc_backends/lib/l4re_file/mmap.cc#L148) |
| P1 | 后台负载的时间隔离 | 独立进程仍共享 CPU、IRQ 和内存带宽。spawnd 将自身持有的 scheduler 和 factory 能力映射给子任务，普通程序可用的调度和资源范围需要结合启动配置核对。 | 明确关键与后台任务的优先级范围、CPU 和 IRQ 亲和性及内存预留。在后台满载时验证关键任务仍满足截止期。[子任务装载逻辑](../pkg/services/spawn/server/src/app_model.cc) |
| P1 | 驱动故障后的有界行为 | devmgr 按设备表启动驱动，记录启动结果后退出。该路径缺少持续监督、故障通知和服务重新绑定。 | 在目标硬件上停掉驱动或模拟无响应，分别测故障检测时间、输出进入预定状态的时间，以及重启后重新提供服务的时间。[devmgr](../pkg/services/devmgr/server/main.cc) |

## 首个实体板验收里程碑

建议先选 BeagleBone Black，现有板级配置已列出 GPIO1 的寄存器和 IRQ。截止期由目标应用给出，测试前固定板卡版本、镜像、时钟配置、输入频率以及允许的后台负载。[BBB 板级资源](boards/beaglebone_black.md)

1. **建立外部测量链。** 用信号源触发 GPIO 输入中断，由用户态驱动通过 IPC 唤醒控制任务，再翻转输出 GPIO。用逻辑分析仪直接测输入、输出两条边沿间的时间。
2. **定位最慢路径。** 系统内记录 IRQ 到达、控制线程就绪、IPC 接收和输出操作四个事件，与外部测量对照。在空载、CPU 满载、网络与存储并发时分别保留最慢样本及其轨迹。
3. **给出承诺依据。** 报告各工况的样本数、实测最大值和漏截止期次数。另行列出最长不可抢占区、优先级干扰、锁与服务阻塞、驱动执行时间及其假设，推导响应时间上界。只有在给定假设下该上界满足应用截止期，才能对这条链作出时限承诺。
