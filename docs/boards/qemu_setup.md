# QEMU ARM virt 使用指南

[返回文档导航](../README.md) · [Shell 和应用](../shell_guide.md) · [其他启动入口](../architecture/boot-entry-config.md)

以下命令在宿主机的仓库根目录执行。先按[环境说明](../../README.md#在-qemu-启动并打开桌面)准备交叉编译器、QEMU 和磁盘工具。

## 启动、登录和退出

```sh
ENTRY=native-shell ./build.sh --board virt all
./run_qemu_virt.sh --cfg native-shell --gtk
```

启动器默认使用两颗 Cortex-A15、48 MiB 内存、800×600 ramfb、GTK、虚拟键盘和触控板。三个 `control-*` 入口使用 64 MiB，为控制服务、桌面和多级管道同时运行预留内核内存。串口连接启动命令所在的终端。图形窗口在桌面程序运行前可能没有内容。

1. 在终端的 `login:` 提示后输入用户名。首次创建的开发盘使用 `root` 和 `12345678`。
2. 登录后在 `root@turingos:~#` 输入 `run lvgl-desktop &`。出现 `lvgl-desktop: UI loop running` 表示程序已进入图形事件循环。
3. 单击图形窗口左下角的「开始」，可切换壁纸、打开应用或退出桌面。桌面和 `lvgl-demo` 共用显示与输入设备，一次运行一个。
4. 关闭 GTK 窗口可结束本次模拟。串口模式可在启动终端按 `Ctrl+C`。启动器使用 `-serial stdio -monitor none`。

开发镜像使用 `-serial_input`，串口的 `Esc` 和功能键交给 Shell 和 `htop`。单按 `Esc` 不再进入内核调试器。需要调试器快捷键时，可将对应[开发入口](../../conf/profiles/dev/modules.list)的内核选项改回 `-serial_esc` 后重新打包。

## 启动日志

默认串口先显示构建标识、内存、GIC、时钟和 CPU 上线信息。系统时钟就绪后，服务日志的方括号内是从启动开始经过的秒数，保留六位小数。服务并发初始化，输出顺序可能随启动变化。

```text
[    0.614145] netd: stack ready, IP 10.0.2.15
[    1.073474] ext4: mounted virtio-blk0 at /etc /home /mnt /opt /root /var
[    1.100150] authd: loaded 1 credential(s) from /etc/shadow
```

看到 `login:` 即可输入用户名。启动时 Shell 最多等待 1 秒确认驱动和服务状态。若出现 `startup not confirmed`，可用同一镜像重新启动并查看模块地址、内存映射、VirtIO 队列和驱动加载细节。

```sh
./run_qemu_virt.sh --headless --verbose-boot
```

直接调用 QEMU 时，添加 `-fw_cfg name=opt/org.turingos/verbose-boot,string=1`。登录后，`dmesg` 可查看当前 Shell 的日志缓冲区，`dmesg -l 4` 只显示警告和更高等级的消息。引导器和内核早期输出需要从串口采集。

## 常用选项

以下每行单独启动一个实例。多个实例同时运行时需要独立的磁盘和互不冲突的网络端口。

```sh
./run_qemu_virt.sh --headless
./run_qemu_virt.sh --gtk --fb-res 1024x768
./run_qemu_virt.sh --vnc 5901
./run_qemu_virt.sh --no-net
./run_qemu_virt.sh --help
```

- `--headless` 保留帧缓冲与输入设备，关闭显示输出。需要窗口时，退出后用 `--gtk` 或 `--vnc` 重新启动。
- `--vnc 5901` 监听宿主机回环地址，可用 `vncviewer localhost:1` 查看。仍需在串口登录并启动桌面。
- `--smp N` 指定核心数。复现 `control-demo`、`control-shared`、`rt-policy` 和 `rt-service` 回归时使用 `--smp 2`。
- `--cfg NAME` 选择已构建的镜像。默认加载 `native-shell`，关闭 `PKG_NATIVE_SHELL` 时默认加载 `minimal`。启动器优先读取 `$BUILD_OUT/artifacts/virt/NAME/bootstrap.elf`，未设置 `BUILD_OUT` 时使用仓库的 `build/` 目录。

## 磁盘与凭据

默认开发盘为 `build/virt_disk.img`，首次启动创建 100 MiB 的 raw ext4 镜像。`--disk 512M` 仅在新建磁盘时指定容量。`--disk-image PATH` 选择已有的非空 raw 镜像。使用 `--no-disk` 会使依赖盘内凭据的登录不可用。

已有磁盘使用 `/etc/shadow`。缺少凭据时，`authd` 会拒绝登录。确需重新初始化开发盘时，先关闭使用该盘的 QEMU 并备份磁盘。下列命令会替换盘内的 shadow 文件。

```sh
tools/run/seed_auth.sh --disk build/virt_disk.img
```

## 网络回显

默认启用用户态网络，宿主 TCP 5555 转发到客户机 5000，UDP 5556 转发到客户机 5001。`--host-port 8080` 只修改 TCP 转发的宿主端口。先在客户机运行以下命令。

```sh
ifconfig
run tcpecho 5000
```

再从宿主机的另一个终端发送测试数据。

```sh
python3 tools/run/tcp_client.py --port 5555
```

## 排障

| 现象 | 检查方法 |
|---|---|
| 找不到镜像 | 检查构建的 `ENTRY`、启动的 `--cfg` 及两条命令的 `BUILD_OUT` 是否一致 |
| 窗口空白 | 回到串口终端登录。确认入口是 `native-shell`、`control-demo` 或 `control-shared`，然后启动桌面 |
| 只有测试输出，没有登录提示 | `rt-service` 等独立镜像只运行实验，改用开发入口 |
| GTK 初始化失败 | 无图形会话时使用 `--headless` 或 `--vnc` |
| 端口占用 | 关闭其他实例，调整 TCP 端口，或用 `--no-net` 运行无需网络的工作 |
| 加载后重启 | 用 `./run_qemu.sh --board virt --check native-shell` 查看 ELF 信息，确认目标架构和入口 |

### 内核调试

下例让 CPU 在引导前暂停，只连接串口，适合排查早期启动。需要完整设备时，按[启动器](../../tools/run/run_qemu_virt.sh)的实际设备参数补齐。用两个宿主终端分别执行。

```sh
qemu-system-arm -M virt -cpu cortex-a15 -m 48M -smp 2 \
  -kernel build/artifacts/virt/native-shell/bootstrap.elf \
  -display none -serial stdio -monitor none -nic none \
  -d guest_errors,unimp,cpu_reset -D /tmp/turingos-qemu.log -s -S
```

```sh
arm-linux-gnueabihf-gdb build/kernel_virt/fiasco.debug
```

在 GDB 中执行 `target remote :1234` 和 `continue`。若调试 `rt-service`，同时换用对应镜像和 `build/kernel_virt_service/fiasco.debug`。
