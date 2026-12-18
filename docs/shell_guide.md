# Native Shell 与应用

[文档导航](README.md) · [QEMU 登录与显示](boards/qemu_setup.md) · [应用开发](../pkg/devkit/README.md)

本页针对 QEMU virt 的 `native-shell`、`control-demo` 和 `control-shared`。以下命令都在登录后的 `root@turingos:~#` 提示符执行。不同板型的 Shell 可用命令和服务权限可能不同。

## 运行与退出

```sh
help
run uname
run lvgl-desktop &
list_tasks
```

`run` 默认等待程序退出。加 `&` 后，Shell 会打印后台任务的句柄，例如 `[5] lvgl-desktop`。可用 `wait 5` 等待该任务，数字换成实际句柄。桌面通过「开始」菜单退出。长期运行的程序如 `hello` 建议放到后台，避免占住当前终端。

| 任务 | 命令 |
|---|---|
| 当前会话 | `help`、`history`、`cd`、`pwd`、`exit` |
| 文件与目录 | `ls`、`cat`、`mkdir`、`rm` |
| 系统信息 | `uname`、`info`、`date`、`uptime`、`env` |
| 任务与日志 | `list_tasks`、`top` 或 `htop`（按 `q` 退出）、`dmesg` |
| 网络 | `ifconfig`、`ping`、`nslookup`、`tcpecho` |
| 观察模拟控制进程 | 在两个控制入口中执行 `run rtstat`。用 `svc restart temp0` 重启温度驱动后，再检查 `instance` 和 `stale_handles` |

串口终端请关闭本地回显。Shell 负责显示输入内容，按回车时可发送 CR、LF 或 CRLF，每次只提交一行。Shell 支持历史记录、方向键、Tab 补全、引号和转义。内建命令直接操作会话。独立工具由 spawnd 从 ROM 装载并继承工作目录。[命令表](../pkg/apps/native_shell/server/src/commands.cc)和[开发镜像模块清单](../conf/profiles/dev/modules.list)分别列出内建命令和随镜像打包的程序。

## 查看 CPU、内存和任务

输入 `top` 或 `htop` 打开同一个全屏监视器。按 `1` 切换分核和汇总视图，按 `E` 切换内存条的 KiB 和 MiB。用方向键或 `j`、`k` 移动，`F6` 或 `s` 切换排序，`I` 反转顺序。按 `/` 筛选命令名，回车保留筛选，`Esc` 清除。按 `?` 看帮助，`q` 或 `F10` 退出。

| 字段 | 读数含义 |
|---|---|
| `Mem`、`RAM` | 整机已用 / 物理总量。已用量等于内核信息页记录的物理 RAM 减去 Moe 页分配器的全局空闲量。可用 `cat /proc/meminfo` 核对，执行 `cat` 本身也会临时占用内存。 |
| `Boot` | 启动时留在 Moe 初始内存池之外的部分，包括内核、启动模块和帧缓冲等。黄色部分已经计入已用量。 |
| `Domain used`、`Swp` | 当前资源域的实际分配量 / 上限。本地 Shell 的上限是 4 MiB，spawnd 和应用共享 12 MiB。当前系统没有启用交换区。 |
| `CPU`、`Avg CPU` | 按每核空闲时间的增量计算忙碌比例。1、5、15 分钟的数值是打开监视器后累计的平滑 CPU 使用率，单位为百分比。内核没有提供 Linux 负载均值所需的运行队列统计。 |
| `Tasks`、`CPU%`、`TIME+` | 列出当前 Shell 和 spawnd 跟踪的任务。`live` 包含正在等待的任务。每行显示主线程的区间 CPU 占比和累计 CPU 时间。独立启动的系统服务只计入整机用量。 |

## 根目录和登录会话

`root` 登录后进入 `/root`。普通账号首次成功登录时，Shell 会尝试创建并进入 `/home/用户名`，镜像不预建普通用户目录。提示符显示用户名、主机名和当前路径，`~` 表示主目录。用 `cd` 或 `cd ~` 返回主目录。可用 `env` 和 `echo $USER $HOME $PWD $PATH` 查看 Shell 环境。

```text
root@turingos:~# ls /
bin   etc   lib   opt   rom   run   sys   var
dev   home  mnt   proc  root  svc   tmp
```

| 目录 | 内容 |
|---|---|
| `/bin`、`/lib`、`/rom` | 前两个目录分别列出 ROM 中的可执行程序和共享库。用 `/bin/cat /etc/hostname` 可读取主机名。内建命令由 Shell 执行。 |
| `/etc` | `hostname` 用于登录提示符，`network` 存放网络配置。`passwd` 是初始账号说明，实际认证由 authd 读取 `shadow`。 |
| `/root`、`/home`、`/mnt` | 管理员的主目录、用户文件和挂载点。 |
| `/opt/apps`、`/var` | 安装包放在 `/opt/apps`，应用数据和缓存分别放在 `/var/lib`、`/var/cache`。日志文件为 `/var/log/syslog`。 |
| `/run`、`/tmp` | 运行状态和临时文件。两者独立，共用 2 MiB 内存盘，重启后清空。 |
| `/dev`、`/proc`、`/sys`、`/svc` | 设备、系统统计、硬件信息和服务状态。 |

旧盘无需迁移。用户文件保留在原位置，`/home` 列表排除系统目录和日志。保留 `/ext4` 兼容入口。应用、数据和日志分别复用原盘上的 `/apps`、`/data`、`/syslog.txt`。目录分类不提供用户权限隔离，整盘访问权限仍由进程持有的能力决定。

## 管道与文件

```sh
echo hello | cat >/tmp/message
echo world >>/tmp/message
cat /tmp/message
mkdir /home/work
cd /home/work
echo saved >note
cat note
cd ..
```

独立程序可以组合 `|`、`<`、`>`、`>>`。新程序通过 `REQUIRES_LIBS += task_io` 和 `LDFLAGS += -u task_io_init` 接入标准输入输出管道和 IPv4 TCP 客户端 socket。访问 ext4、共享 `/tmp` 或 `/data` 时还需链接 `ext4_client` 和 `-u ext4_client_module_init`。

## 安装应用和授权

以下示例会在开发盘安装一个测试程序，并授予访问应用数据目录的权限。

```sh
app install logger v1 /rom/exectest data
app status logger
run app run logger --caps /data/log
```

- `app install NAME VERSION FILE` 支持本架构的 ELF 和导出 `main` 的 WASM，单文件上限为 4 MiB。可加 `sha256=HEX` 校验摘要。
- 安装的 ELF 默认不获得可选服务权限，可授予 `net`、`tmp`、`data`。`data` 暴露 `/data`，对应磁盘上的 `/var/lib`。
- 有上一份通过校验的版本时，用 `app rollback NAME` 回滚。WASM 通过 WAMR 运行。[SDK 指南](../pkg/devkit/README.md)介绍如何构建程序和准备开发盘。

## 服务管理

`svc restart temp0` 会重启测试温度服务。验证重启、网络回显、应用授权和回滚可在宿主机运行[系统服务回归](../tests/qemu/ci_system_services.py)。脚本使用独立临时磁盘。
