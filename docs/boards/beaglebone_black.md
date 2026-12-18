# BeagleBone Black (AM335x) 适配说明

[文档导航](../README.md) · [实时硬件验收](bbb-rt.md) · [板级配置](../../conf/boards/bbb/board.conf) · [GPIO 实验台](../architecture/rt-validation.md#bbb-实验台的时间合同)

当前已完成镜像构建和 ELF 结构检查。AM335x 需要在真实 BBB 上验证启动和外设时序。通用串口入口为 `bbb-native-shell`（默认）和 `bbb-sd-shell`，专用的 `bbb-rt-gpio` 会改变 GPIO 引脚方向，使用前请阅读实验台的接线与验收条件。

## UART0 启动日志和交互控制台

默认入口 `bbb-native-shell` 使用 **J1 上的 UART0**。按 [BeagleBoard 官方 J1 引脚表](https://docs.beagleboard.org/boards/beaglebone/black/ch07.html#serial-header)连接 3.3 V USB 转 TTL 串口模块。只接下表三根线，板卡单独供电。不要接模块的电源脚、5 V TTL 或传统 RS-232 电平。

| BBB J1 | USB 转串口模块 |
|---|---|
| 1 · GND | GND |
| 4 · RX | TX |
| 5 · TX | RX |

在宿主机打开串口，设置为 **115200、8N1、无流控**。以下命令中的设备名需与实际转换器一致。建议打开终端后再启动板子。

```sh
picocom -b 115200 -d 8 -p n -f n /dev/ttyUSB0
```

1. 先确认 U-Boot 能在 J1 上输出和接收按键。[bootstrap](../../pkg/bootstrap/server/src/platform/omap.cc) 打开 UART0 时钟并传递基址 `0x44e09000` 和 IRQ 72。[OMAP 驱动](../../pkg/drivers/drivers-frst/uart/src/uart_omap35x.cc) 沿用引导程序的串口初始化，未自行设置引脚复用和波特率分频。
2. 启动 TuringOS 后检查引导和内核输出。内核设置接收中断时应看到 `serial: UART on IRQ 72`。[开发入口](../../conf/profiles/dev/modules.list) 使用 `-serial_input`，单按 `Esc` 会交给前台程序。控制台通过 L4 虚拟控制台连接 Shell，无需另行启动 getty。
3. 看到 `TuringOS 1.0 (ttyS0)`、`login:` 后使用镜像中的账号登录，再用 `help`、`ls /`、`htop` 检查输入和刷新。终端关闭本地回显。Shell 负责回显和密码掩码，支持 CR、LF 和 CRLF。专用实验入口 `bbb-rt-gpio` 和 `bbb-rt-stress` 不启动交互 Shell。
4. 核对串口上的 `storage` 挂载结果。两个入口的登录凭据均来自镜像内的 `/rom/board-shadow`，数据分区上的 `/etc/shadow` 不参与登录。

## 首次设置串口账号

未配置凭据时能观察启动日志，但无法登录。下面的命令在宿主机仓库根目录运行，通过终端读取自选密码，仅新建凭据文件。已有文件会保留。设置后按下一节重新构建并使用新镜像启动。

```sh
python3 - <<'PYBOARD'
from getpass import getpass
from hashlib import sha256
from pathlib import Path
import os

path = Path(os.getenv("BUILD_OUT") or "build") / "credentials/bbb/board-shadow"
if path.exists():
    raise SystemExit(f"保留已有文件 {path}")
password = getpass("BBB root 密码（最多 63 字节）: ")
if not 0 < len(password.encode()) <= 63 or password != getpass("再次输入密码: "):
    raise SystemExit("请检查密码长度和两次输入")
salt = os.urandom(16)
digest = sha256(salt + password.encode()).hexdigest()
path.parent.mkdir(parents=True, exist_ok=True)
with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w") as out:
    out.write(f"root:{salt.hex()}:{digest}\n")
print(path)
PYBOARD
```

## 构建与镜像检查

默认开发入口通过 authd 验证串口登录。构建前按[启动配置](../architecture/boot-entry-config.md)准备 `$BUILD_OUT/credentials/bbb/board-shadow`。未提供文件时 ROM 中的账号列表为空。根据数据存放位置，在宿主机选择对应的构建入口。U-Boot 从哪里加载 ELF 与数据盘选择相互独立。

**板载 eMMC（默认）**

```sh
ENTRY=bbb-native-shell ./build.sh --board bbb all
./run_qemu.sh --board bbb --check bbb-native-shell
readelf -l "${BUILD_OUT:-build}/artifacts/bbb/bbb-native-shell/bootstrap.elf"
```

**microSD**

```sh
ENTRY=bbb-sd-shell ./build.sh --board bbb all
./run_qemu.sh --board bbb --check bbb-sd-shell
readelf -l "${BUILD_OUT:-build}/artifacts/bbb/bbb-sd-shell/bootstrap.elf"
```

发布镜像位于 `build/artifacts/bbb/<入口名>/bootstrap.elf`。默认内核构建目录为 `build/kernel_arm/`。指定 `BUILD_OUT` 时用该路径替换 `build/`。

**上板前核对地址。** 本次检查的 `bbb-native-shell` ELF 入口和首个 LOAD 段物理地址均为 `0x81000000`。旧说明中的 `0x80000000` 是 RAM 基址，直接用它生成 uImage 会与这份镜像的入口不一致。部署前请按实际 ELF、U-Boot 配置和板上可用内存核对装载地址、入口及镜像占用范围。`--check` 只读取 ELF 头，未启动板卡。

## 持久化数据分区

每个镜像仅给 ext4fs 分配一个控制器的寄存器页。按 [BBB 板卡设计](https://docs.beagleboard.org/beaglebone-black.pdf#page=52)和 [AM335x 引脚配置](https://github.com/torvalds/linux/blob/master/arch/arm/boot/dts/ti/omap/am335x-bone-common.dtsi)，板载 eMMC 使用 MMC1，microSD 使用 MMC0。引导阶段打开相应时钟并设置引脚。驱动按 1 位总线进行单扇区 PIO 传输，要求 512 字节逻辑扇区。eMMC 只访问用户区，检测到其他硬件分区或已启用的易失写缓存时拒绝挂载。暂不支持运行中换卡。

### 准备数据盘

1. 在宿主 Linux 或板上的维护系统中，用 `lsblk -o NAME,MODEL,SIZE,TYPE,FSTYPE,LABEL,PARTTYPE,START,MOUNTPOINT` 核对介质、启动分区与现有文件。先备份数据。保持 Bootloader、分区表和现有系统分区不变，选择一个单独的空数据分区。没有合适分区时可以先用内存盘启动。
2. 数据分区从第 2048 个扇区或之后开始。MBR 使用未设置活动标志的 `0x83` 主分区。GPT 使用无属性标志的 Linux filesystem data 分区、标准保护 MBR 和有效的主分区表（最多 128 项，每项 128 字节）。分区不能重叠。只允许一个符合条件的 ext4 卷标为 `TURINGDATA`。
3. 在仓库根目录运行以下命令。需要 e2fsprogs，默认创建 64 MiB 普通文件，可用 `--size-mib` 调整，最小 16 MiB。工具拒绝覆盖已有路径，生成 4 KiB 块、启用 extent、无日志的 ext4 文件系统。

```sh
python3 tools/run/mk_bbb_data.py "${BUILD_OUT:-build}/bbb-data.ext4"
```

4. 确认目标**空分区**已卸载且容量至少与镜像相同。使用维护系统的分区镜像写入功能，将文件写到该分区起始处。写入会覆盖目标分区上的原有内容。禁止写入整盘、引导分区或 eMMC 的 boot0/boot1。需要更多可用空间时，在首次写入前按分区大小生成镜像。已有符合要求的数据分区可直接使用，后续更新 ELF 无需重写数据镜像。

### 启动和验证

串口应显示 `MMC1 eMMC: TURINGDATA start=...` 或 `MMC0 microSD: TURINGDATA start=...`，随后出现 `mounted MMC1 eMMC` 或 `mounted MMC0 microSD`。此时 `/etc`、`/home`、`/mnt`、`/opt`、`/root` 和 `/var` 由数据盘提供。系统日志路径为 `/var/log/syslog`。`/tmp` 和 `/run` 使用内存。

未检测到卡、分区不合适或挂载失败时，会打印失败原因和 `using volatile RAM only`，改用 2 MiB 临时内存盘。**此时重启会丢失修改。** 系统不会格式化实体盘，也不会改用另一块介质。运行中发生读写故障时返回 I/O 错误，需检查介质并重新启动。

首次上板可登录后在 Shell 运行以下命令，等待命令返回并停止其他写入后再重启。无日志文件系统在写入中断电可能损坏，避免带电拔卡。

```sh
echo bbb-test >/home/probe
echo temporary >/tmp/probe
cat /home/probe
```

重启后 `cat /home/probe` 应输出 `bbb-test`，`cat /tmp/probe` 应提示文件不存在。仓库的 `tests/host/ci_bbb_storage.sh` 用寄存器模型和实际 lwext4 执行写入、刷盘后从卸载前的快照重新挂载、读回及 `e2fsck` 检查。真机仍需核对时钟、引脚、串口和重启后的读回结果。

## 代码与设备配置

### 主仓库

| 文件 | 说明 |
|------|------|
| `conf/boards/bbb/bbb-hw.io` | IO 服务硬件配置（UART0、GPIO1、I2C1、RTC） |
| `conf/boards/bbb/bbb-emmc.io`、`bbb-sd.io` | 独立的 MMC1、MMC0 虚拟总线配置 |
| `conf/profiles/dev/bbb-shell.lua` | 两个串口入口共用的 io、RTC、authd、ext4fs、syslogd 与 native_shell 配置 |
| `pkg/services/filesystem/ext4/server/src/` | AM335x MMC 驱动、分区识别与 lwext4 块设备适配 |

### 内核、平台与驱动

**kernel 子模块：**
- `kernel/src/templates/globalconfig.out.arm-omap3-am33xx`
  - Cortex-A8 内核模板，启用 `CONFIG_PF_OMAP=y`、`CONFIG_PF_OMAP3_AM33XX=y`
- `kernel/src/kern/arm/bsp/omap/` 下已有 OMAP3/AM33xx BSP，包含 UART、timer、PIC 支持

**l4mk 子模块：**
- `l4mk/conf/platforms/omap3_am33xx.conf`
  - RAM 基址 `0x80000000`（512 MiB），UART0 `0x44e09000`，GPIO1 `0x4804c000`，I2C1 `0x4802a000`

**驱动包：**
- `pkg/drivers/i2c-driver/server/src/am335x.h` — AM335x I2C 控制器驱动（基于 TRM SPRUH73 Ch21）
- `pkg/drivers/spi-driver/server/src/am335x.h` — AM335x McSPI 控制器驱动（基于 TRM SPRUH73 Ch24）
- `pkg/drivers/rtc/server/src/am335x_rtc.cc` — AM335x RTC 驱动（基于 TRM SPRUH73 Ch20）
- `pkg/drivers/io/io/server/src/drivers/gpio/omap.cc` — OMAP3/AM33xx GPIO 驱动（寄存器布局兼容）
- `pkg/bootstrap/server/src/platform/omap.cc` — AM33xx 时钟初始化（CM_WKUP/CM_PER）

---

## 硬件地址参考（AM335x TRM SPRUH73）

| 外设 | 基址 | IRQ | 时钟寄存器 |
|------|------|-----|-----------|
| UART0 | 0x44E09000 | 72 | CM_WKUP + 0xB4 |
| GPIO1 | 0x4804C000 | 98 | CM_PER + 0xAC |
| I2C1 | 0x4802A000 | 71 | CM_PER + 0x48 |
| McSPI0 | 0x48030000 | 65 | CM_PER + 0x4C |
| MMC0（microSD） | 0x48060000 | 使用轮询 | CM_PER + 0x3C |
| MMC1（eMMC） | 0x481D8000 | 使用轮询 | CM_PER + 0xF4 |
| RTC | 0x44E3E000 | 75 | CM_WKUP（已上电） |
| DMTIMER1（普通内核） | 0x44E31000 | 67 | CM_WKUP + 0xC4 |
| DMTIMER2（实时实验） | 0x48040000 | 68 | CM_PER + 0x80 |

---

## 待完成工作

### UART0 和 I2C1 引脚复用验证

AM335x 外设引脚复用需通过 Control Module（基址 `0x44E10000`）配置。
U-Boot 在移交控制权前通常已完成基本 pinmux，但若系统不经 U-Boot 冷启动，需在 bootstrap 里补充：

| 引脚功能 | 寄存器偏移 | 目标模式 |
|---------|-----------|---------|
| UART0_RXD | 0x970 | mode 0，输入，上拉 |
| UART0_TXD | 0x974 | mode 0，输出 |
| I2C1_SCL (SPI0_D1) | 0x958 | mode 2，输入，上拉 |
| I2C1_SDA (SPI0_CS0) | 0x95C | mode 2，输入，上拉 |

建议先上板用 U-Boot 启动验证基本串口，确认 pinmux 行为后再决定是否需要在 bootstrap 里添加。

### SPI 硬件配置

`bbb-hw.io` 和 `bbb-native-shell.cfg` 目前未覆盖 McSPI0（基址 `0x48030000`，IRQ 65）。
需要时按照 I2C 的方式添加设备声明和 vbus。

### 在真实 BBB 硬件上启动验证

所有地址和配置基于 TRM 推导，尚未经过真实硬件测试。
建议通过 JTAG 或 UART0 serial console 观察 bootstrap 输出，确认内核正常启动。
