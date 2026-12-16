#!/bin/bash
# QEMU 启动脚本 - ARM Virt Platform

echo "=========================================="
echo "  TuringOS QEMU 测试 - Virt Platform"
echo "=========================================="

PROJ_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"

# ---- 命令行参数解析 ----
NET_MODE="shell" # 默认启用网络
HOST_PORT=5555   # 主机侧端口，转发到 guest:5000
GPU_MODE="ramfb" # GPU 模式：启用 ramfb + 显示输出
VNC_PORT=5900    # VNC 端口（--gpu --vnc 时使用）
CFG_NAME="" # 指定配置名称 (--cfg <name> → bootstrap_<name>.elf)
GPU_DISPLAY="gtk" # 显示后端：gtk（默认）/ vnc
FB_RES="800x600"  # 帧缓冲分辨率
SMP_CPUS=2       # 默认双核
DISK_SIZE="100M" # 虚拟磁盘大小（设为空字符串禁用磁盘）
DISK_IMAGE=""
UART_MODE=""     # virtio-serial 串口（--uart 启用）

while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-net)
            NET_MODE=""
            shift
            ;;
        --net-shell)
            NET_MODE="shell"
            shift
            ;;
        --host-port)
            HOST_PORT="$2"
            shift 2
            ;;
        --gpu)
            GPU_MODE="ramfb"
            GPU_DISPLAY="${GPU_DISPLAY:-vnc}"
            shift
            ;;
        --vnc)
            GPU_DISPLAY="vnc"
            if [[ "$2" =~ ^[0-9]+$ ]]; then
                VNC_PORT="$2"
                shift
            fi
            shift
            ;;
        --headless) GPU_DISPLAY="none"; shift ;;
        --gtk)
            GPU_DISPLAY="gtk"
            shift
            ;;
        --fb-res)
            FB_RES="$2"
            shift 2
            ;;
        --smp)
            SMP_CPUS="$2"
            shift 2
            ;;
        --cfg)
            CFG_NAME="$2"; shift 2 ;;
        --no-smp)
            SMP_CPUS=1
            shift
            ;;
        --disk-image)
            if [[ $# -lt 2 || ! -f $2 || ! -s $2 ]]; then
                echo "--disk-image requires an existing, nonempty raw image" >&2
                exit 2
            fi
            DISK_IMAGE="$2"
            DISK_SIZE=""
            shift 2
            ;;
        --disk)
            DISK_IMAGE=""
            DISK_SIZE="$2"
            shift 2
            ;;
        --no-disk)
            DISK_IMAGE=""
            DISK_SIZE=""
            shift
            ;;
        --uart)
            UART_MODE="pty"
            shift
            ;;
        --help|-h)
            echo ""
            echo "用法: $0 [选项]"
            echo ""
            echo "选项:"
            echo "  --cfg NAME            指定配置 (加载 bootstrap_NAME.elf)
                        常用配置:
                          native-shell      原生 Shell (默认)
                          control-demo      控制线程绑 CPU 1，普通应用在 CPU 0 (至少 2 核)
                          control-shared    控制线程与普通应用共享 CPU 0 (至少 2 核)
                          control-recovery  故障注入实验，自动退出客户端和温度驱动 (至少 2 核)
                          rt-affinity       CPU 0 中断与 CPU 1 压力隔离 (至少 2 核)
                          rt-policy         同核优先级继承、预算与外设 IRQ (至少 2 核)
                          rt-service        跨核设备服务、内核追踪和 pthread PI (至少 2 核)
                          lvgl-demo         图形演示
                          uart-test         virtio-serial Vcon 服务器 + 客户端 (需 --uart)
                          cyclictest        调度延迟基准测试
  --no-net              禁用网络"
            echo "  --net-shell           启用网络 (默认已启用)"
            echo "  --host-port PORT      主机转发端口 (默认 5555)"
            echo "  --gpu                 启用 GPU 调试 (ramfb + GTK 窗口，默认)"
            echo "  --vnc [PORT]          VNC 显示，可选端口 (默认 5900)"
            echo "  --headless            保留 ramfb 和输入设备，仅通过串口交互"
            echo "  --gtk                 GTK 窗口显示 (需要本地桌面环境)"
            echo "  --fb-res WxH          帧缓冲分辨率 (默认 800x600)"
            echo "  --smp N               CPU 核心数 (默认 2，Fiasco 最多 16)"
            echo "  --no-smp              单核模式"
            echo "  --disk SIZE           虚拟磁盘大小 (默认 100M，如 512M, 1G)"
            echo "  --disk-image PATH     使用已有的 raw ext4 开发盘"
            echo "  --no-disk             禁用虚拟磁盘"
            echo ""
            echo "示例:"
            echo "  $0                                        # native-shell 带网络启动 (默认)"
            echo "  $0 --no-net                               # 不带网络启动"
            echo "  $0 --cfg uart-test --uart                # virtio-serial Vcon 服务器 + 客户端"
            echo "  $0 --host-port 8080                      # 自定义转发端口"
            echo "  $0 --disk 512M                           # 512MB 虚拟磁盘"
            echo "  $0 --no-disk                             # 禁用虚拟磁盘"
            echo "  $0 --gpu                   # GPU 调试，VNC 监听 :5900"
            echo "  $0 --gpu --vnc 5901        # GPU 调试，VNC 监听 :5901"
            echo "  $0 --gpu --gtk             # GPU 调试，GTK 窗口"
            echo "  $0 --gpu --fb-res 1920x1080 # 1080p 帧缓冲"
            echo ""
            echo "GPU 调试说明:"
            echo "  --gpu 模式启用 QEMU ramfb 设备，bootstrap 自动配置帧缓冲。"
            echo "  L4Re 通过 'vesa' capability 访问帧缓冲 (由 MOE 从 VBE 信息注册)。"
            echo "  使用 conf/profiles/bench/fb-test.cfg 运行帧缓冲测试:"
            echo "    ./build.sh --board virt all"
            echo "    $0 --gpu  (另一终端连接 VNC: vncviewer localhost:5900)"
            echo ""
            echo "TCP server 测试:"
            echo "  1. 先构建: ./build.sh --board virt --pkg native_shell"
            echo "  2. 启动:   $0 --net-shell"
            echo "  3. 在 shell 中输入: net"
            echo "  4. 在另一终端: python3 tools/run/tcp_client.py --port $HOST_PORT"
            exit 0
            ;;
        *)
            echo "未知参数: $1 (使用 --help 查看帮助)"
            shift
            ;;
    esac
done

out="${BUILD_OUT:-$PROJ_ROOT/build}"
if [[ -z $CFG_NAME ]]; then
    CFG_NAME=native-shell
    if grep -qs '^# CONFIG_PKG_NATIVE_SHELL is not set$' "$out/l4re_virt/.kconfig"; then CFG_NAME=minimal; fi
fi
if [[ ( $CFG_NAME == control-* || $CFG_NAME == rt-affinity || $CFG_NAME == rt-policy || $CFG_NAME == rt-service ) && $SMP_CPUS -lt 2 ]]; then
    echo "$CFG_NAME requires CPU 0 and CPU 1. Use --smp 2 or more." >&2
    exit 2
fi
IMAGE="$out/artifacts/virt/$CFG_NAME/bootstrap.elf"
if [[ ! -f $IMAGE ]]; then echo "Warning: published image missing, using intermediate ELF" >&2; IMAGE="$out/l4re_virt/images/bootstrap_${CFG_NAME}.elf"; fi
if [[ ! -s $IMAGE ]]; then
    echo "请先运行 ENTRY=$CFG_NAME ./build.sh --board virt all" >&2
    exit 1
fi
echo "找到镜像: $IMAGE"

# The virt board profile builds ARMv7 Cortex-A15 images.
MACHINE_TYPE="arm"
QEMU_ARCH="qemu-system-arm"
CPU="-cpu cortex-a15"
MEM="-m 48M"
# The control pair, manager and desktop must fit alongside a three-stage
# pipeline. At 48 MiB Fiasco's global kernel allocator runs out of pages.
if [[ $CFG_NAME == control-* ]]; then MEM="-m 64M"; fi
MACHINE="-M virt"

# ---- 网络参数 ----
NET_ARGS=""
if [ "$NET_MODE" = "shell" ]; then
    NET_ARGS="-netdev user,id=net0,hostfwd=tcp::${HOST_PORT}-:5000,hostfwd=udp::5556-:5001 -device virtio-net-device,netdev=net0,bus=virtio-mmio-bus.0"
    echo ""
    echo "网络模式: 用户 NAT (slirp)"
    echo "  客户机 IP : 10.0.2.15   DNS: 10.0.2.3"
    echo "  TCP 转发  : localhost:${HOST_PORT} → 客户机:5000 (TCP echo)"
    echo "  UDP 转发  : localhost:5556 → 客户机:5001 (UDP echo)"
    echo ""
    echo "启动后在 shell 中输入 'net' 启动 TCP echo server"
    echo "测试命令 (在另一终端):"
    echo "  python3 tools/run/tcp_client.py --port ${HOST_PORT}"
    echo "  echo 'hello' | nc -u localhost 5556   # UDP echo (需先输入 'udp')"
    echo "  ping 10.0.2.2                         # 在 shell 内 ping QEMU 网关"
fi

# ---- GPU / 显示参数 ----
GPU_ARGS=""
INPUT_ARGS=""
DISPLAY_ARGS="-nographic"
SERIAL_ARGS="-serial mon:stdio"

if [ -n "$GPU_MODE" ]; then
    # ramfb: QEMU 将帧缓冲暴露给 fw_cfg，bootstrap 自动检测并初始化
    # 分辨率通过 fw_cfg "opt/org.l4re/fb_res" 传递
    GPU_ARGS="-device ramfb -fw_cfg name=opt/org.l4re/fb_res,string=${FB_RES}"

    # virtio-input: keyboard (bus.3) + tablet (bus.4) for LVGL pointer/keypad
    INPUT_ARGS="-device virtio-keyboard-device,bus=virtio-mmio-bus.3 -device virtio-tablet-device,bus=virtio-mmio-bus.4"

    case "$GPU_DISPLAY" in
        vnc)
            VNC_IDX=$(( VNC_PORT - 5900 ))
            DISPLAY_ARGS="-display vnc=127.0.0.1:${VNC_IDX}"
            echo ""
            echo "GPU 模式: ramfb + VNC"
            echo "  分辨率 : ${FB_RES}"
            echo "  VNC 端口: ${VNC_PORT} (显示 :${VNC_IDX})"
            echo "  连接命令: vncviewer localhost:${VNC_PORT}"
            echo "           或 vncviewer localhost::${VNC_PORT}"
            ;;
        none) DISPLAY_ARGS="-display none" ;;
        gtk)
            DISPLAY_ARGS="-display gtk"
            echo ""
            echo "GPU 模式: ramfb + GTK 窗口"
            echo "  分辨率: ${FB_RES}"
            ;;
        *)
            DISPLAY_ARGS="-display gtk"
            echo ""
            echo "GPU 模式: ramfb + GTK 窗口 (默认)"
            ;;
    esac

    # GPU 模式下 serial 单独走 stdio（不用 mon:stdio 以免干扰显示）
    SERIAL_ARGS="-serial stdio -monitor none"

    echo "  启动配置: $CFG_NAME"
    echo "  输入设备: virtio-keyboard (bus.3) + virtio-tablet (bus.4)"
fi

# ---- 磁盘参数 ----
DISK_ARGS=()

if [[ -n $DISK_IMAGE || -n $DISK_SIZE ]]; then
    # 创建虚拟磁盘（如果不存在），并用 mkfs.ext4 预格式化
    if [[ -z $DISK_IMAGE ]]; then
        DISK_IMAGE="$out/virt_disk.img"
    fi
    if [[ -n $DISK_SIZE && ! -f $DISK_IMAGE ]]; then
        echo ""
        echo "创建虚拟磁盘: $DISK_IMAGE ($DISK_SIZE)"
        mkdir -p "$(dirname "$DISK_IMAGE")"
        (
            set -e
            disk_tmp=$(mktemp "${DISK_IMAGE}.XXXXXX")
            trap 'rm -f "$disk_tmp"' EXIT
            qemu-img create -f raw "$disk_tmp" "$DISK_SIZE"
            echo "预格式化 ext4 文件系统..."
            mkfs.ext4 -b 4096 -O ^has_journal -F "$disk_tmp"
            "$PROJ_ROOT/tools/run/seed_auth.sh" --disk "$disk_tmp"
            # Publish the initialized image without replacing a concurrently created disk.
            ln "$disk_tmp" "$DISK_IMAGE" || test -f "$DISK_IMAGE"
        )
        if [ "$?" -ne 0 ]; then exit 1; fi
        echo "虚拟磁盘创建并格式化完成"
    fi

    # 添加 VirtIO 块设备 (virtio-mmio transport, not PCIe)
    DISK_ARGS=(-drive "if=none,id=vdisk,file=${DISK_IMAGE//,/,,},format=raw"
               -device virtio-blk-device,drive=vdisk,bus=virtio-mmio-bus.1)
    echo ""
    echo "磁盘设备: VirtIO Block (bus=virtio-mmio-bus.1 → 0xa000200)"
    echo "  磁盘路径: $DISK_IMAGE"
else
    echo ""
    echo "警告: ext4 文件系统需要虚拟磁盘，请添加 --disk 100M 或使用默认启动"
fi

# ---- 串口参数 (virtio-serial, bus.2) ----
UART_ARGS=""
if [ -n "$UART_MODE" ]; then
    UART_ARGS="-chardev pty,id=uart_pty,mux=off -device virtio-serial-device,bus=virtio-mmio-bus.2 -device virtconsole,chardev=uart_pty"
    echo ""
    echo "串口设备: virtio-serial (bus=virtio-mmio-bus.2 → 0xa000400)"
    echo "  pty 路径将在 QEMU 启动时打印，例如:"
    echo "    char device redirected to /dev/pts/5 (label uart_pty)"
    echo "  连接命令: picocom /dev/pts/5  或  cat /dev/pts/5"
    echo "  使用配置: --cfg uart-test"
fi

echo ""
echo "使用架构: $MACHINE_TYPE"
echo "镜像路径: $IMAGE"
echo ""
echo "启动 L4Re 系统..."
if [ -n "$GPU_MODE" ]; then
    echo "按 Ctrl-C 退出 QEMU"
else
    echo "按 Ctrl-A X 退出 QEMU"
fi
echo "CPU 核心数: $SMP_CPUS"
echo "------------------------------------------"

# shellcheck disable=SC2086
$QEMU_ARCH \
    $MACHINE \
    $CPU \
    $MEM \
    -smp "$SMP_CPUS" \
    -kernel "$IMAGE" \
    $DISPLAY_ARGS \
    $SERIAL_ARGS \
    $GPU_ARGS \
    $INPUT_ARGS \
    $NET_ARGS \
    "${DISK_ARGS[@]}" \
    $UART_ARGS
