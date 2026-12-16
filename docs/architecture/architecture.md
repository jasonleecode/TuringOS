# TuringOS 的统一实时架构

后续开发顺序、与 QNX 8.0 的行为差异及验收条件见[实时系统开发路线图](qnx-roadmap.md)。

TuringOS 在同一个 Fiasco 微内核上运行实时任务、普通应用和用户态服务。构建入口决定把哪些程序装入镜像。Ned 在启动时给各进程分配调度权限、内存、内核对象和通信端点。运行中的每条任务链有自己的时限和资源约束。

这套设计参考了 QNX 的[线程级调度](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/kernel_SchedulingAlgorithms.html)和[按实时性要求组织服务](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/what_is_realtime.html)。TuringOS 使用 Fiasco 和 L4Re 的现有机制。下图对应实际可构建的双核 `virt/control-demo`。

```mermaid
flowchart TB
  subgraph U["用户空间"]
    subgraph RT["CPU 1 · 实时任务"]
      T["定时输入进程"] <-->|"私有 IPC · 64 B 请求"| C["控制进程"]
    end
    subgraph GP["CPU 0 · 普通应用"]
      A["Shell / 应用 / 可选桌面"]
      R["rtstat"]
    end
    P["4 KiB 状态页"]
    T -->|"唯一写者"| P
    P -->|"只读映射"| R
    subgraph S["CPU 0 · 用户态驱动与系统服务"]
      X["spawnd / drvd / devmgr"]
      IO["io / 网卡 / 块设备 / RTC"]
      F["netd / ext4fs / authd / syslogd"]
    end
    A --> X
    A --> F
    F --> IO
    L["L4Re · Ned 配置与装载 · Moe 分配器和调度代理"]
    L -.-> RT
    L -.-> GP
    L -.-> S
  end
  K["Fiasco 微内核 · 调度 / IPC / 中断 / 定时器 / 地址空间"]
  L --> K
  RT --> K
  S --> K
  K --> H["CPU / RAM / 设备"]
```

图中 CPU 编号表示启动配置授权的集合。内核、sigma0、Moe、Ned 和硬件中断另行分析。此入口使用定时器模拟输入，没有连接实体执行器。

### 必须分核吗

QNX 在 SMP 环境中允许线程跨核运行，也能通过 runmask 绑定到一个或一组核心。调度器在亲和性允许的就绪线程中按优先级调度。参见 [QNX 多核处理](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/multicore.html)和[调度规则](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.getting_started/topic/s1_procs_Scheduling_rules.html)。

TuringOS 将绑核作为部署选择。上图的 `control-demo` 用 CPU 1 运行控制链，CPU 0 承载普通应用和常规服务。[rt-policy 同核实验](rt-policy.md) 把高优先级请求者、低优先级服务、持锁线程和计算负载都放到 CPU 0，CPU 1 接收虚拟 RTC 中断。单核系统可以采用优先级抢占，但任何共享服务、中断和阻塞时间都需要纳入分析。

## 同一内核上的两条路径

- **实时路径**由 Ned 直接启动两个进程。输入进程按绝对时间释放，通过私有端点向控制进程发出请求，校验序号和输出值。一次只允许一个未完成请求。服务线程固定为更高优先级。控制循环无需经过进程装载器、网络、文件系统或日志服务。
- **普通路径**沿用完整的开发系统。Shell 通过 spawnd 启动应用。驱动由 devmgr 和 drvd 管理。系统服务向具备相应权限的客户端提供 IPC 接口。
- **状态交接**采用单向共享内存。输入进程更新一页固定内存。spawnd 仅持有只读副本，并按[应用授权表](../../pkg/services/spawn/server/src/app_policy.h)向 ROM 中的 `rtstat` 转交读取权限。客户端检查页权限和控制端点缺失。它最多尝试八次读取一致快照，无法读取时返回错误。读取者停止运行不会使发布者等待。

## 资源配置

[domains.lua](../../conf/profiles/domains.lua) 定义可复用的配置。每次启动有配额的进程时，Ned 都创建一套独立的用户态分配器、区域映射工厂、内核对象工厂和调度代理。下表适用于 [control-demo.cfg](../../conf/profiles/dev/control-demo.cfg) 与 [native-shell.cfg](../../conf/profiles/dev/native-shell.cfg) 组合。

| 对象 | 允许的 CPU | 优先级上限 | 内存配额 | 内核对象配额 |
|---|---:|---:|---:|---:|
| 控制进程 | 1 | 81 | 2 MiB | 128 KiB |
| 定时输入进程 | 1 | 80 | 2 MiB | 128 KiB |
| 普通服务，如 io、netd 和 ext4fs | 0 | 40 | 沿用系统分配器 | 沿用系统工厂 |
| drvd 及其后代 | 0 | 30 | 4 MiB | 384 KiB |
| spawnd 及其后代 | 0 | 20 | 12 MiB | 768 KiB |
| 本地 Shell | 0 | 20 | 4 MiB | 256 KiB |

调度上限限制线程可以申请的优先级。分配器配额由组内进程共享。两者都不提供 CPU 执行时间预算。实时进程启动时提前映射并固定装载段，预触栈，预热 IPC，确认自己的 CPU 集合和内存配额，并验证迁移到 CPU 0 会被拒绝。独立的 `rt-loop` 和 BBB 实验入口复用同样的配额策略，在 CPU 0 运行。

## 构建和观察

```sh
ENTRY=control-demo ./build.sh --board virt all
python3 tests/qemu/ci_system_services.py --entry control-demo
```

自动回归在临时磁盘上启动两次，使用双核、48 MiB 内存和本地网络回显。要交互查看，可执行 `./run_qemu_virt.sh --cfg control-demo --smp 2 --headless`，按开发系统流程登录后执行以下命令。

```sh
run rtstat
exectest --cpu-load
run rtstat
```

`samples` 是完成周期数，`last_ns` 是最近一次从计划释放到校验回复的耗时，`max_ns` 是本次启动以来的最大值，`sum_ns` 是累计耗时。两次快照的累计耗时之差除以周期数之差，得到区间均值。此区间也包含启动命令的时间。单次启动最大值不能归因于其中某个区间。

| 观测结果 | 含义 |
|---|---|
| `RUNNING` | 已读取一致且足够新的状态，`ro=1` 表示确认观察端的页权限为只读 |
| `FAILED` | 控制链检测到 RPC 或时限失败，已停止继续发出请求 |
| `STALE` | 快照超过三个周期未更新，或时间戳异常 |
| 无法读取 | 状态尚未发布、发布中断、权限不符合要求或没有得到一致快照 |

## 保证边界

当前功能测试采用 50 ms 周期和 40 ms 截止期。一次失败即停止，过期动作不补发。启动失败和发布者异常退出还可能表现为状态缺失或过期。普通应用的运行不依赖控制进程持续响应。

对于共享服务，仍需分别验证 IPC 等待、互斥锁竞争、驱动队列和优先级反转。当前专用控制进程的固定优先级不能推导出通用 IPC 优先级继承。硬实时验收还需要在目标板上限定 IRQ 路由、共享缓存与总线干扰、执行预算和最长阻塞时间，完成[外部测量与故障验证](rt-validation.md)。单核板不适用这份双核布局。
