# BeagleBone Black (AM335x) 适配说明

[文档导航](../README.md) · [实时硬件验收](bbb-rt.md) · [板级配置](../../conf/boards/bbb/board.conf) · [GPIO 实验台](../architecture/rt-validation.md#bbb-实验台的时间合同)

当前已完成镜像构建和 ELF 结构检查。AM335x 需要在真实 BBB 上验证启动和外设时序。通用串口入口为 `bbb-native-shell`，专用的 `bbb-rt-gpio` 会改变 GPIO 引脚方向，使用前请阅读实验台的接线与验收条件。

## 构建与镜像检查

默认开发入口通过 authd 验证串口登录。构建前按[启动配置](../architecture/boot-entry-config.md)准备 `$BUILD_OUT/credentials/bbb/board-shadow`。未提供文件时 ROM 中的账号列表为空。以下命令在宿主机执行。

```sh
ENTRY=bbb-native-shell ./build.sh --board bbb all
./run_qemu.sh --board bbb --check bbb-native-shell
readelf -l "${BUILD_OUT:-build}/artifacts/bbb/bbb-native-shell/bootstrap.elf"
```

发布镜像位于 `build/artifacts/bbb/bbb-native-shell/bootstrap.elf`。默认内核构建目录为 `build/kernel_arm/`。指定 `BUILD_OUT` 时用该路径替换 `build/`。

**上板前核对地址。** 本次检查的 `bbb-native-shell` ELF 入口和首个 LOAD 段物理地址均为 `0x81000000`。旧说明中的 `0x80000000` 是 RAM 基址，直接用它生成 uImage 会与这份镜像的入口不一致。部署前请按实际 ELF、U-Boot 配置和板上可用内存核对装载地址、入口及镜像占用范围。`--check` 只读取 ELF 头，未启动板卡。

## 代码与设备配置

### 主仓库

| 文件 | 说明 |
|------|------|
| `conf/boards/bbb/bbb-hw.io` | IO 服务硬件配置（UART0、GPIO1、I2C1、RTC） |
| `conf/profiles/dev/bbb-native-shell.cfg` | ned 启动配置：io、RTC 与 authd 服务，随后启动 native_shell |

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
| RTC | 0x44E3E000 | 75 | CM_WKUP（已上电） |
| DMTIMER1（普通内核） | 0x44E31000 | 67 | CM_WKUP + 0xC4 |
| DMTIMER2（实时实验） | 0x48040000 | 68 | CM_PER + 0x80 |

---

## 待完成工作

### Pinmux 初始化（需真实硬件验证后再做）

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
