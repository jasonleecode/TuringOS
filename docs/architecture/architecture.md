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
      M["rtmgr"]
      D["temp0 · 实时采样线程"]
      IO["io / 网卡 / 块设备 / RTC"]
      F["netd / ext4fs / authd / syslogd"]
    end
    T <-->|"限时读取"| M
    M <-->|"托管消息"| D
    X -->|"进程回收后撤销实例"| M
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

TuringOS 将绑核作为部署选择。上图的 `control-demo` 用 CPU 1 运行输入与控制线程，CPU 0 承载温度驱动、管理器和普通应用。[control-shared](../../conf/profiles/dev/control-shared.cfg) 只把输入与控制线程移到 CPU 0，便于用相同负载验证同核竞争。两种部署都要计入 CPU 0 上的设备等待。[rt-policy 同核实验](rt-policy.md) 单独验证优先级反转和 CPU 1 上的虚拟 RTC 中断。

## 同一内核上的两条路径

- **实时路径**由 Ned 启动输入进程、控制进程和 `rtmgr`。每次释放后，输入线程先通过管理器向 `temp0` 请求读数，随后经私有端点向控制线程发出 64 字节请求，校验序号和模拟输出。任一时刻最多一个同步请求。网络、文件系统和日志服务均不在这条调用链中。
- **温度驱动**在同一进程中保留 Shell 的普通 RPC 和独立的实时采样线程。两条路径读取同一个按时钟变化的模拟温度。实时线程基础优先级为 25，管理器在交付前将它调至请求者的 80，并把调度结果随消息交给它。输入线程验证返回的优先级、模拟标志和温度范围。真实单总线转换未接入这条限时路径。
- **普通路径**沿用完整的开发系统。Shell 通过 spawnd 启动应用。驱动由 devmgr 和 drvd 管理。系统服务向具备相应权限的客户端提供 IPC 接口。
- **状态交接**采用单向共享内存。输入进程更新一页固定内存。spawnd 仅持有只读副本，并按[应用授权表](../../pkg/services/spawn/server/src/app_policy.h)向 ROM 中的 `rtstat` 转交读取权限。客户端检查页权限和控制端点缺失。它最多尝试八次读取一致快照，无法读取时返回错误。读取者停止运行不会使发布者等待。

## 资源配置

[domains.lua](../../conf/profiles/domains.lua) 定义可复用的配置。每次启动有配额的进程时，Ned 都创建一套独立的用户态分配器、区域映射工厂、内核对象工厂和调度代理。下表适用于 [control-demo.cfg](../../conf/profiles/dev/control-demo.cfg) 与 [native-shell.cfg](../../conf/profiles/dev/native-shell.cfg) 组合。

| 对象 | 允许的 CPU | 优先级上限 | 内存配额 | 内核对象配额 |
|---|---:|---:|---:|---:|
| 控制进程 | 1 | 81 | 2 MiB | 128 KiB |
| 定时输入进程 | 1 | 80 | 2 MiB | 128 KiB |
| rtmgr | 0、1，主线程在 0 | 100 | 2 MiB | 192 KiB |
| 普通服务，如 io、netd 和 ext4fs | 0 | 40 | 沿用系统分配器 | 沿用系统工厂 |
| drvd 及其后代 | 0 | 30 | 4 MiB | 384 KiB |
| spawnd 及其后代 | 0 | 20 | 12 MiB | 768 KiB |
| 本地 Shell | 0 | 20 | 4 MiB | 256 KiB |

调度上限限制进程通过自己的代理申请的优先级。`rtmgr` 用独立的调度权限调整已登记的采样线程。分配器配额由组内进程共享。输入和采样线程另由管理器发放 50 ms 周期的预算，目标分别为 20 ms 和 12 ms，各留 2 ms 余量。控制线程在接收每个请求前授予自己 4 ms 前台额度，基础优先级 45，收到合格调用后最高继承到 80。输入与控制进程会提前映射并固定装载段、预触栈、预热控制 IPC，并验证迁到授权集合以外的 CPU 会被拒绝。独立的 `rt-loop` 和 BBB 实验入口在 CPU 0 运行，不依赖温度服务。

## 驱动重启与句柄失效

`drvd` 只把 `rt_temp` 转交给温度驱动。`devmgr` 单独持有 `reset_temp`，输入线程持有 `rt_sensor`。监督进程确认旧进程已退出后，先要求管理器撤销旧登记并释放线程能力，收到确认后才能再次装载。撤销可以重试。启动频率受既有的每 30 秒最多 3 次限制，首次启动也计数。

受监督驱动每次登记分配一个新实例号。后续请求携带实例号，实例号过期时返回 `ESTALE`。24 位会话令牌的高 12 位表示实例，低 12 位为会话序号，两者均从 1 开始，用尽时返回 `EOVERFLOW`。单读者会话的租期为 500 ms，从成功打开或最后一次通过身份和令牌检查的读取算起。不同客户端的失败打开不能续租，原客户端重新打开会替换旧会话。重启后旧令牌读取返回 `EBADF`，输入线程丢弃该令牌，到下一周期才允许重新打开。已交付的操作不会自动重放。

静态监督端点支持有预算、锁、出站依赖和池成员身份的服务。撤销时取消出站请求，未交付请求可改派，已经交付的请求返回重置。无法验证一致性的遗留锁进入不可恢复状态。新实例重置预算和请求记账。

控制入口在 CPU 1 独立运行优先级 101 的心跳线程。单次应答限时 30 ms，两次尝试间隔 35 ms。连续三次失败后，Ned 结束旧管理器并重绑私有端点，最多重启三次。管理器代号占实例号高 2 位，每代允许 1 至 1023 号受监督实例。设备和输入线程收到 `ESTALE` 时重新登记。丢失的请求不重放。管理器重启不会重建已丢失的锁所有权或应用数据。

## 构建和观察

```sh
for entry in control-demo control-shared; do
    ENTRY=$entry ./build.sh --board virt all || exit 1
    python3 tests/qemu/ci_system_services.py --entry "$entry" || exit 1
done
```

自动回归在临时磁盘上启动两次，使用双核、64 MiB 内存、无窗口的 ramfb 桌面和本地网络回显。要交互查看，可执行 `./run_qemu_virt.sh --cfg control-demo --smp 2 --headless`，按开发系统流程登录后执行以下命令。

```sh
run rtstat
exectest --cpu-load
svc restart temp0
run rtstat
```

`samples` 是完成周期数，`last_ns` 是最近一次从计划释放到校验回复的耗时，`max_ns` 是本次启动以来的最大值，`sum_ns` 是累计耗时。两次快照的累计耗时之差除以周期数之差，得到区间均值。此区间也包含启动命令的时间。单次启动最大值不能归因于其中某个区间。

`reads + unavailable` 应等于完成周期数。`valid` 和 `output` 对应本周期，`instance` 和 `priority` 取自最后一次成功读取。`stale_handles` 统计拒绝旧令牌的次数。`device_max_us` 包含失败和超时返回的耗时。`recovery_us` 从连续无效样本的第一次尝试计至新实例首次成功读取，包含等待下次释放的时间。

| 观测结果 | 含义 |
|---|---|
| `RUNNING` | 已读取一致且足够新的状态，`ro=1` 表示确认观察端的页权限为只读 |
| `INITIALIZING`、`WAIT_DEVICE`、`READY` | 初始化、等待有效设备读数和首次有效读数已到达。启动探测单独计数 |
| `DEGRADED`、`RECOVERING` | 缺样或正在复核新样本。两种状态都抑制输出 |
| `FAILED` | `phase=SAFE_STOP`，控制链已停止，需重新启动 |
| `STALE` | 快照超过三个周期未更新，或时间戳异常 |
| 无法读取 | 状态尚未发布、发布中断、权限不符合要求或没有得到一致快照 |

## 保证边界

当前功能测试采用 50 ms 周期和 40 ms 截止期。控制端预热后，输入端最多等待设备 5 秒。每周期前 8 ms 用于设备打开和读取。首次启动、缺样和换代后要求同一实例连续两次有效，才能恢复模拟输出。缺样期间将输出置零，连续 20 次缺样、控制 RPC 失败或总耗时超限时锁定安全停止。`suppressed` 统计被抑制的周期，正常运行时等于 `unavailable + checks`。

在控制入口运行 `run rtstat --device`，可通过进程内的 [devfs 工厂](../../pkg/runtime/devfs/include/temperature.h)检查 `/dev/temp0`。观察者只读取控制链发布的合格样本，无法触发采样或控制输出。`read` 返回四个 32 位字段，依次为周期序号、实例号、百分之一摄氏度和跳过的周期数。不同打开各自消费，`dup` 共享游标。`poll` 等待更新，`ioctl(FIONREAD)` 查询可读字节数。无新样本时非阻塞读返回 `EAGAIN`，换代返回 `ESTALE`，过期或停止返回 `EIO`。观察进程每 2 ms 检查页变化并唤醒本地等待者。进程退出不会占用驱动会话。
