# 实时路径、隔离和构建复测

本页对应[架构评审](../reviews/architecture-review-2026-12.md)中的 P0、P1。验证覆盖独立实验镜像以及[控制任务与普通应用共存的系统镜像](architecture.md)。实体板、生产截止期和可接受的干扰范围尚待确认，当前数据不能建立硬实时保证。

## 运行边界

| 路径 | 已实施的约束 | 仍需注意 |
|---|---|---|
| [virtio-net](../../pkg/services/netd/server/tx_ring.h) | 16 个独立 2 KiB 发送槽，按设备完成 ID 回收。发布和消费之间使用 DMA 屏障。队列满立即返回 `ERR_MEM`，异常完成停止复用 | 假定 virt 一致性 DMA，发送由 lwIP 核心锁串行化。永久停顿会持续背压，异常队列需要重启设备，未实现在线自动恢复 |
| [互斥锁](../../patches/l4re.patch) | 4 种互斥锁使用同一套等待队列。绝对实时时钟转换成 KIP 截止时间。每进程预留 128 个定时等待节点，池空返回 `EAGAIN`，超时返回 `ETIMEDOUT` | 超时节点在解锁时回收。持锁者停顿会消耗节点。普通锁未启用优先级继承，控制链不使用这些锁。rt-service 单独链接了可选 PI 后端 |
| 锁页 | 未实现的 `mlock`、`mlock2`、`mlockall` 和解锁操作报告 `ENOSYS` | 使用 Ned 提前映射和固定段，预触栈、预热 IPC。实际稳态缺页数仍需上板跟踪 |
| [进程启动](../../conf/profiles/dev/native-shell.cfg) | 在 Ned 里为进程组指定 Moe 内存分配器、RM 工厂、内核对象工厂和调度代理。spawnd 在有界分配器下装载并传递相同权限，拒绝根分配器。调度代理对优先级取上限，拒绝空 CPU 交集 | 配额是组内共享上限。不同应用仍可互相争用组内资源。独立实时入口不启动 spawnd、网络、存储和 shell |

下表取自启动配置。内核对象列为工厂的字节额度，不能直接换算成线程数。内存额度也不等于预留同等物理内存。

| 入口与进程组 | 可用 CPU | 优先级上限 | 内存 | 内核对象 |
|---|---|---:|---:|---:|
| virt 开发版 spawnd 及其后代 | 0 | 20 | 12 MiB | 768 KiB |
| virt 驱动加载器及其后代 | 0 | 30 | 4 MiB | 384 KiB |
| 各板直接启动的 shell | 0 | 20 | 4 MiB | 256 KiB |
| SMP 测试中的 spawnd 及其后代 | 0、1 | 20 | 12 MiB | 768 KiB |
| 独立实验的控制进程 | 0 | 81 | 2 MiB | 128 KiB |
| 独立实验的定时输入或 GPIO 进程 | 0 | 80 | 2 MiB | 128 KiB |
| virt 实时镜像后台负载 | 0 | 1 | 2 MiB | 128 KiB |
| control-demo 控制进程 | 1 | 81 | 2 MiB | 128 KiB |
| control-demo 定时输入进程 | 1 | 80 | 2 MiB | 128 KiB |

内核、sigma0、Moe、Ned 和硬件镜像的 io 服务属于受信任的基础设施。BBB 的 io 独占 GPIO1 总线，输入输出进程只拿专用 vbus，控制进程没有 vbus。通用 BBB shell 不再接收 sigma0 或复合设备总线。

## 构建与自动回归

```sh
export JOBS=12 BUILD_OUT="$(mktemp -d)"
tests/host/ci_rt_host.sh
for entry in rt-check rt-loop rt-policy rt-service smp-spawn-bench-ci native-shell control-demo; do
    ENTRY=$entry ./build.sh --board virt all || exit 1
done
python3 tests/qemu/ci_realtime.py
tests/qemu/ci_smp_smoke.sh --image "$BUILD_OUT/artifacts/virt/smp-spawn-bench-ci/bootstrap.elf" -n 3
python3 tests/qemu/ci_system_services.py
python3 tests/qemu/ci_system_services.py --entry control-demo
tests/host/ci_build_smoke.sh
```

- `ci_rt_host.sh` 验证延迟回收、乱序、重复或越界完成、队列停顿、索引回绕、直方图、并发读取共享状态页以及模拟采集记录的验收逻辑。还检查优先级传递、死锁环、超时、锁交接顺序、预算更新和响应时间分析。
- `rt-check` 用非零墙钟偏移测试锁，覆盖超时、池耗尽、解锁后重新获取和不支持锁页的错误。周期测试在两核上各取 50 个样本，周期 50 ms，要求零漏周期、零超限。一般 `cyclictest` 的 `-M` 默认为零，`-b` 单独限制迟到微秒数，`-c` 指定轮转分配的首个 CPU。
- `rt-loop` 在 CPU 0 上运行定时器和低优先级计算负载，通过独立 IPC gate 向另一进程发送 64 字节请求并检查序号、响应和输出值。只允许一个未完成请求，共 50 次，周期 50 ms。超时终止，不重发过期动作。
- [rt-service](rt-service.md) 在独立内核配置上核对双核消息与 pthread 继承、设备会话、RTC 中断读数、预算补充和同级轮转。
- [rt-policy](rt-policy.md) 用同核竞争检验显式 IPC 和锁的优先级继承，验证协作预算，并用 QEMU GICv2 事件跟踪复核外设中断目标核心。
- `rt-check` 和 `rt-loop` 采用 40 ms 的**虚拟机功能门槛**。调试中一次 20 ms 周期、15 ms 阈值的运行出现 17.531 ms 最大迟到。保留原 `cyclictest` 入口的 1 ms 压力配置，硬件截止期独立验收。
- 系统服务测试使用临时磁盘和网络回显，检查 CPU 越界迁移、驻留内存与内核对象超额申请、进程授权及重启。另经 spawnd 的真实管道执行 512 轮 128 B 写入与读回，逐帧检查内容。默认要求吞吐至少 131072 B/s、最大单轮耗时至多 100 ms、客户线程 CPU 时间至多 500 ms。可通过 `PIPE_MIN_BPS`、`PIPE_MAX_NS`、`PIPE_MAX_CPU_US` 调整。线程时间受内核计时粒度影响，可能为零，不含服务端开销。
- `ci_build_smoke.sh` 自建临时树，覆盖独立 procfs 和 cyclictest、冷构建、重复构建、删除产物、触碰静态库、板间隔离及 minimal。两个输出目录的一致性也可分别执行 `BUILD_OUT=... ./build.sh --board virt all` 后用 `cmp` 检查两个 `artifacts/virt/native-shell/bootstrap.elf`。

### 本轮回归记录

2026-12-16 在双核 QEMU ARM virt、Cortex-A15、48 MiB、GICv2 上连续启动 `rt-service` 五次。两处独立输出目录生成的引导 ELF 逐字节相同，SHA-256 为 `305c490bf5954f4b4f6d707b404ec553af6c899ec54514c17a386af0a487cd58`。

| 检查 | 结果 | 证据边界 |
|---|---|---|
| 跨核同步 | 5/5 轮完成 15 → 80 的跨核传递，普通锁持有者解锁后恢复 10。每轮两把待恢复锁，一把修复，一把拒绝后续加锁 | 经过 pthread 析构的退出。强制销毁及服务失联待测 |
| 设备会话 | 两个进程通过 `/dev/rtclock` 打开、复制描述符、读出相同的 RTC 样本并关闭，峰值 2 个会话，结束为 0 | 设备读取通过管理器转发，客户端初始化阶段仍分配文件对象 |
| Pager 请求 | 预算线程和设备线程的基线分别为 9 次和 11 次，预热后各轮增量均为 0 | 预算线程观测 500 ms，设备线程从第一次成功采样后观测到最后一条消息。只覆盖所测线程和代码段 |
| 前台 CPU 时间 | 5 次启动报告的峰值依次为 5,412、5,481、5,822、5,498、5,080 µs | 5,000 µs 配额在五轮中均发生超支。回归检查降级与补充机制，强制上限仍未达标 |

主机使用 `JOBS=8`，为 `virt/control-demo` 和 `--pkg klog --compile-only` 各先执行一次准备，再连续测五次相同命令。无改动耗时中位数分别为 0.909 s 和 0.904 s，未编译、链接或重新打包。独立的 `JOBS=16` 构建回归中，空输出目录构建 `virt/native-shell` 用时 169 s，后续无改动检查约 1 s。测试期间还有其他编译或 QEMU 负载，不能直接与历史冷构建时间作性能比较。

`native-shell`、`control-demo` 分别通过两次带盘启动的网络、存储、应用回滚与授权回归。后者在两次启动快照中观测到的最大响应为 18.49552 ms。SMP 冒烟通过 3/3 轮。i.MX6UL 在 QEMU 到达登录提示。BBB 与 RPi4 仅完成镜像构建和 ELF 检查，未取得实体板采样。

### 双核共存复测（2026-12-16）

空目录与增量构建的 `virt/control-demo` 逐字节一致，SHA-256 为 `2a995b6257ad97e9057d92eb59a88108b61feed26f7e4d9f649e7fea064045c5`。QEMU Cortex-A15 双核、48 MiB 下，控制进程与定时输入进程分别验证 CPU 限制，普通应用验证迁移到 CPU 1 被拒绝。仅获授权的观察程序能读取状态页，检查了只读权限和控制端点缺失。

| 取样区间 | 完成周期 | 区间平均响应 | 本次启动截至区间末的最大响应 |
|---|---:|---:|---:|
| 登录后空闲 | 25 | 0.852 ms | 5.611 ms |
| CPU 0 计算负载约 2 秒 | 44 | 0.712 ms | 5.611 ms |
| 驱动重启、网络回显、存储和应用测试 | 126 | 1.162 ms | 6.776 ms |
| 重启后的持久化和回滚检查 | 28 | 1.140 ms | 5.494 ms |

各区间包含取样命令的启动时间，重启后重新累计。控制链超过 40 ms 门槛会停止并标记失败，本轮各次快照均为 `RUNNING`。一次测试不足以推断负载变化与延迟变化之间的因果关系。默认 `native-shell` 同样通过两次带盘启动。独立实时镜像的 100 个周期样本无漏周期和超限，控制测试完成 50 次请求。SMP 测试 3/3 轮通过。

### 引入共存入口前的基线（2026-12-15）

| 平台 | 已验证的范围 |
|---|---|
| virt | 开发版、锁、控制链、SMP、最小系统均构建。前四项运行 QEMU 回归。现代 virtio 模式另验证至网卡和服务就绪 |
| i.MX6UL | QEMU 启动到串口登录提示 |
| BBB | 开发版和 GPIO 专用版交叉编译并打包，未上板 |
| RPi4 | 使用独立的 Arm GNU 12.3.1 工具链交叉编译并打包。本机默认 AArch64 GCC 9 不能编译当前 Fiasco，QEMU 4.2.1 也没有 raspi4b 机型，未运行 |

QEMU ARM virt，Cortex-A15，双核，48 MiB。完整系统两次启动通过。一次管道测试得到 2,286,957 B/s、最大单轮 833,120 ns、客户线程 CPU 时间 12,000 µs。SMP 冒烟 3/3 轮通过。两轮周期测试各采集 100 个样本，漏周期和超限均为 0，最大迟到分别为 8,196,256 ns 和 13,417,552 ns。两轮跨进程控制测试各完成 50 次请求，最大端到端延迟分别为 1,377,480 ns 和 4,757,624 ns，低优先级负载进程均正常结束。以上是在虚拟机中的抽样结果。

同一工作区两份独立输出目录的 virt 开发镜像逐字节一致，SHA-256 为 `187a9b37061e87968984b581143683718cd3e15b8e3ac74c2d40934791afda72`。未测不同宿主或不同工具链之间的一致性。时间默认取内核提交时间，发布镜像使用固定序号，去除路径相关的调试链接校验值。开发目录仍保留调试符号。

在本机用 12 个并行任务测得，连续 5 次无改动的 `all` 中位数为 0.75 s，连续 5 次 `--pkg klog --compile-only` 为 0.77 s。切换命令后的首次单包检查约 9 至 11 s。缓存只记录每块板最近一次稳定成功的命令，按源码、工具、环境和输出树的文件元数据判定。更改命令、删除产物或触碰归档都会重新执行 Make。切换外部 SDK 或修改树外依赖时可用 `TURINGOS_FAST_BUILD=0` 跳过快捷检查。未证明冷构建提速。

## BBB 实验台的时间合同

**只在已确认引脚用途的独立实验台使用** [bbb-rt-gpio](../../conf/profiles/rt/bbb-rt-gpio.cfg)。该镜像会配置 GPIO1 第 12 位为上升沿输入并驱动第 13 位输出。上电前由实验人员核实板卡版本、复用、电压、时钟和接线。固件需启用 GPIO1 时钟，完成引脚复用，两线初始为输入，保留此 bank 和 IRQ 96 给实验。程序不配置时钟或复用，遇到占用、映射或直接 IRQ 绑定失败时停止。

下列数值为本次选用的实验参数，未经产品需求确认。以外部输入的上升沿为起点，以输出翻转为终点。标称周期 10 ms，最小间隔 10 ms，最大突发 1 个，截止期 2 ms。输入共 1,000 次，输出从低开始，依次为高、低。首个输入等待约 10 s，后续等待约 100 ms。IRQ 到达后经一次有截止时间的 IPC 决策，校验通过才写输出。失败退出时请求拉低并将引脚恢复为输入。掉电、进程卡死等场景的输出状态需要另行验证。

```sh
ENTRY=bbb-rt-gpio ./build.sh --board bbb all
image="$BUILD_OUT/artifacts/bbb/bbb-rt-gpio/bootstrap.elf"
sha256sum "$image"
# 上板后保留串口日志。看到 GPIO READY 后注入脉冲并采集。
python3 tests/hardware/check_gpio.py edges.csv --serial serial.log --image "$image" \
    --board-id "$BOARD_ID" --uncertainty-ns "$INSTRUMENT_ERROR_NS"
```

采集文件第一行是 `timestamp_ns,channel,level`，时间戳取同一外部时基。仅采集输入上升沿和所有输出边沿，依次为 `in,1` 和 `out,1` 或 `out,0`。检查器拒绝缺失、额外、错序和错误电平，输入间隔须在 10 至 20 ms 之间。每次延迟加仪器不确定度必须不大于 2 ms。报告记录板卡标识、镜像、串口日志及采集文件摘要。实验人员应核对所刷镜像与报告摘要一致。

**尚无实体板实测。** 内部计时从 IRQ 交付后开始，不覆盖引脚到中断的时延。验收还需在指定频率、最大允许 IRQ 负载、缓存和总线干扰下，测定最长关中断区、调度阻塞、IPC 及输出写入开销，检查稳态缺页和栈高水位。只有这些上界与干扰假设支持截止期，并且同一镜像通过外部测量与故障测试，才能给出硬实时结论。

### 在同一份采集上核对响应时间模型

给上述 `check_gpio.py` 命令加上 `--model bounds.json` 可额外运行[固定优先级响应时间分析](../../tests/hardware/rt_response.py)。不传模型时只报告本次采样最大值、计入仪器不确定度的 `observed_upper_ns` 和样本余量。提供模型时，还核对板号、所用镜像的 SHA-256、周期和截止期。工具不能自行确认板上运行的是这个文件。

以下 JSON 为字段模板。需要实证的字段保留空值，工具会拒绝直接使用。时间单位均为 ns。请替换完整干扰源列表，记录所用频率、缓存、内核配置、测量或静态分析依据。

```json
{
  "board": null,
  "image_sha256": null,
  "bounds_source": null,
  "period_ns": 10000000,
  "deadline_ns": 2000000,
  "path_wcet_ns": null,
  "release_jitter_ns": null,
  "blocking_ns": null,
  "interference": [
    {"name": "timer", "min_interval_ns": null, "wcet_ns": null, "jitter_ns": null}
  ]
}
```

限于单核、固定优先级、一次只有一个请求的 GPIO 链。将整条链保守地按最低优先级计算。以外部边沿到线程可运行的释放延迟、整个路径的执行时间上界和累计阻塞上界之和作为 `base`。应计入中断屏蔽、调度、跨进程调用、缓存和总线干扰、输出写入及任何自挂起，避免漏项或重复。每个干扰源必须能保证任意长度为 `R` 的区间内至多有 `ceil((R + jitter) / min_interval)` 份工作，包括区间开始前尚未完成的工作。同优先级竞争者如能抢占执行时间也要计入。无法给出这些界时，该模型不适用。

从 `R = base` 开始，迭代 `R_next = base + Σ ceil((R + jitter) / min_interval) × wcet`。基本递推见 [York 固定优先级分析第 3.1.2 节](https://www.cs.york.ac.uk/rts/static/papers/R%3ABurns%3A2005a.pdf#page=7)。达到不动点后报告 `conditional_bound_ns`、各源干扰和理论余量。超出截止期、未收敛、模型与实验不匹配或实测最大值加不确定度超出模型界均返回失败。计算结果只对给定上界和干扰假设有效。测试用的合成数据不能作为产品的 WCET 证据。
