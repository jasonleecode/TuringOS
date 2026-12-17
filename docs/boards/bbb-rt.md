# BBB 实时内核与硬件验收

2026-12-16 · 已交叉构建三个 ARM 镜像，未在 AM3358 上执行。只在独立实验台运行两个 GPIO 镜像。压力镜像会写入片上存储器、启动 DMA、加载 PRU0 固件并使能能够复位整板的看门狗。

先阅读[板卡和启动要求](beaglebone_black.md)及[外部边沿采集合同](../architecture/rt-validation.md#bbb-实验台的时间合同)。GPIO 基线与压力实验都使用 10 ms 标称周期和 2 ms 截止期。这是测试门槛，产品需求需另行确定。

## 构建与隔离

```sh
export BUILD_OUT="${BUILD_OUT:-$PWD/build}"
for entry in bbb-native-shell bbb-rt-gpio bbb-rt-stress; do
    ENTRY="$entry" ./build.sh --board bbb all || exit 1
    ./run_qemu.sh --board bbb --check "$entry" || exit 1
done
python3 tests/hardware/check_bbb_images.py
```

[镜像检查器](../../tests/hardware/check_bbb_images.py)核对未压缩的 ARM ELF、入口、内嵌内核、IRQ 配置、PRU 固件和实验驱动。可用 `--pasm /path/to/pasm` 重汇编[PRU 源码](../../pkg/drivers/bbb-lab/firmware/mailbox.p)，检查与驱动内置的 40 字节是否逐字节一致。普通构建无需安装 PRU 工具链。本次用 [BeagleBoard 发布的 TI pasm](https://github.com/beagleboard/am335x_pru_package/tree/1e9ff57815b84af028451d23e37482ced711c098/pru_sw/utils/pasm_source) 0.87 复核。

| 镜像 | 内核输出 | 使用范围 |
|---|---|---|
| `bbb-native-shell` | `kernel_arm` | 普通串口系统，仍用 DMTIMER1 定时 |
| [bbb-rt-gpio](../../conf/profiles/rt/bbb-rt-gpio.cfg) | `kernel_arm_service` | 独立 GPIO、CPU 预算探测和分段计时 |
| [bbb-rt-stress](../../conf/profiles/rt/bbb-rt-stress.cfg) | `kernel_arm_service` | 额外启动 [bbb-lab](../../pkg/drivers/bbb-lab/src/main.cc)，独占实验设备 |

## 十三项检查

| 编号 | 实现 | 实体验收重点 |
|---|---|---|
| HW-01 | GPIO1A 用 IRQ 98，检查两组中断使能并回读状态清除结果 | 核实引脚复用、单沿单响应 |
| HW-02 | AM335x 读 SIR_IRQ，处理伪中断，初始化全部四组屏蔽，IRQ 0 可分发 | 同时挂起多条线、清除和再触发 |
| HW-03 | 时钟优先级 2、GPIO1A 4、PRU 12、普通 32、UART0 60，数值越小越优先 | 验证仲裁次序和连续后台中断下的阻塞。保持内核现有非嵌套入口 |
| HW-04 | 校验 24 MHz 晶振配置，DMTIMER2 自由运行，扩展成 64 位计数。KIP 的微秒和纳秒读取通过 SVC 访问同一计数器 | 跨越至少两次 32 位回绕，与外部时基对照 |
| HW-05 | IRQ 68 单次比较驱动超时队列和预算到期，处理编程期间已经错过比较的情况 | 500 µs 额度探测必须出现预算中断、降级，实际前台用量不得超过探测上限 1 ms |
| HW-06 | 分别记录异常入口及 CPU 锁路径的屏蔽峰值、显式 CPU 锁持有峰值与样本数、比较中断迟到峰值 | 观察长临界区及插桩成本。未覆盖所有直接修改 CPSR 的汇编路径 |
| HW-07 | 记录 1,000 个序号的 IRQ 分发、用户唤醒、控制回复、输出写回分段，结束后再打印 | 核对最慢外部事件的同序号记录及仪器误差 |
| HW-08 | 实验内核空闲时用 yield，检查 MPU PLL 锁定、倍频和分频配置是否稳定 | 固件固定工作点，记录实际频率、温升和供电。内核不调整电压，不关闭硬件保护 |
| HW-09 | 提前映射并固定程序段，预触栈和记录区，检查输入及控制线程的 Pager 请求。压力驱动用独占 OCMC 页保存进度 | 检查稳态缺页、预留页归属及读回数据 |
| HW-10 | 使用独占 EDMA 通道在 32 KiB 连续固定内存的两个半区间复制，每次 16 KiB | 在持续拷贝期间检查完整数据、超时、总线干扰和截止期 |
| HW-11 | WDT1 由控制序号、DMA 前进和 PRU 应答共同驱动，正常结束时停用 | 中途停止外部输入，检查复位原因、重启和输出状态 |
| HW-12 | 检查 PRU0 空闲，复位、加载和回读固定固件，通过本地 DRAM 邮箱交换递增序号，结束时停核 | 验证超时和拒绝旧序号，PRU1 保留 |
| HW-13 | 双核 virt 的 [rt-affinity](../../conf/profiles/bench/rt-affinity.cfg) 和 rt-policy 反向绑定中断与计算负载，检查越权迁移和 GIC 确认目标 | BBB 是单核，物理多核干扰需另选硬件 |

[内核补丁](../../patches/kernel-am33xx.patch)中的计数器每约 179 秒回绕。即使没有近期超时，也会设置最长 60 秒的维护唤醒。若中断长期关闭、调试器暂停或硬件停止计数超过设计范围，不能继续使用该次结果。比较重编程保留 2 µs 起步的保护时间，超时队列的最短间隔为 10 µs。计数分辨率、实际唤醒误差和最坏响应时间是三个不同指标。

## 压力镜像的硬件前提

标准 BBB 的芯片资料见 [TI AM335x 技术手册](https://www.ti.com/lit/ug/spruh73q/spruh73q.pdf)，重点核对第 2、4、6、8、11、20、25 章和实际硅版本勘误。板上用户 LED 也使用 GPIO1，实验期间不得运行其他使用这个 bank 的驱动。[BBB 板级设计](https://docs.beagleboard.org/latest/boards/beaglebone/black/ch06.html)

在基线测试通过后再使用压力镜像。检查[实验总线](../../conf/boards/bbb/bbb-lab.io)中的所有资源。固件需要开启 OCMC、TPCC、TPTC0、PRU-ICSS 和 WDT1 的时钟，释放 PRU-ICSS 局部复位，预留 PRU0、WDT1 和整个 EDMA 控制器。驱动检测到时钟未就绪、PRU 正在运行或通道冲突时会拒绝开始。进程没有 PRCM 写权限。

- 确认 `0x40308000–0x40308fff` 没有固件、引导数据或其他使用者。驱动会改写此页。PRU0 仅使用本地 DRAM、控制寄存器和指令 RAM。
- EDMA 使用通道、PaRAM、TCC 31 和队列 0。仅驱动进程持有实验总线。驱动验证连续映射、物理地址范围、完成位与数据。物理 DMA 绕过进程页表，驱动属于可信代码，软件地址检查无法提供 IOMMU 隔离。DMA 完成状态不明时保留缓冲直到复位。
- 看门狗依赖约 32 kHz 时钟。初始等待约 15 秒，第一次有效报告后约 3 秒，需测量实际时间。进度为启动、首次输出、每 32 次及最终第 1,000 次。失败后可能自动重启，避免无人值守的反复复位。上电、崩溃及复位时的引脚电平需独立核验。
- 中断采集与控制决策仍在 Cortex-A8 执行。PRU 的邮箱应答验证固件和通信链路，不能用于推导 GPIO 响应上界。

## 验收记录

采集前保留入口目录中的 `manifest.json` 和 `bootstrap.elf`。引导时记录 `TURINGOS_BUILD` 后的 64 位十六进制标识。见到 `GPIO READY` 时，将同一次启动打印的 `BBB_RUN` 数值、板卡编号和构建标识写入采集文件。运行号取自启动后的纳秒时钟，仅用于防止误配，可能在不同启动间重复。CSV 前两行如下。

```csv
BBB_RUN,<运行号>,<板卡编号>,<构建标识>
timestamp_ns,channel,level
```

GPIO 输出先按内核分发时间检查本次截止时间。实验暂给引脚到分发和最终检查到输出各留 100 µs，超过窗口立即停止并执行拉低和释放操作。验证时要单独测量两段延迟以及抢占对检查到写入间隔的影响。

采集到完整的串口日志后，分别在基线和压力实验的数据目录运行[采集检查器](../../tests/hardware/check_gpio.py)。下面的路径假定在项目根目录操作，两个实验各自保留 `edges.csv` 和 `serial.log`。

```sh
for profile in baseline stress; do
    entry=bbb-rt-gpio
    if [ "$profile" = stress ]; then entry=bbb-rt-stress; fi
    python3 tests/hardware/check_gpio.py "$profile/edges.csv" \
        --serial "$profile/serial.log" --profile "$profile" \
        --image "$BUILD_OUT/artifacts/bbb/$entry/bootstrap.elf" \
        --board-id "$BOARD_ID" --uncertainty-ns "$INSTRUMENT_ERROR_NS" || exit 1
done
```

必须等到 `GPIO READY` 后再注入信号。两个实验均要求单次运行的 1,000 个样本完整、无漏沿、无错误电平，外部响应加测量误差不超过 2 ms。另存固件工作点、时钟源、负载配置和板卡编号。BBB_TIMING 和 BBB_LOCK 是开机至采样结束时的累计观测，计数单位为 24 MHz 时钟周期，包含初始化和插桩成本。内部时间从内核选择 IRQ 98 开始，外部时间从引脚上升沿开始。检查器按事件序号对齐，不能直接相减两个时钟的绝对值，也不能累加独立峰值作为分析上界。

中途停止输入的复位实验需单独采集，不能混入正常运行的 1,000 次记录。另需按[响应时间模型](../architecture/rt-validation.md#在同一份采集上核对响应时间模型)给出可信的阻塞和干扰上界。目前尚无实体采样，不能据此声明已达到产品硬实时要求。
