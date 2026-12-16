# Native Shell 与应用

[文档导航](README.md) · [QEMU 登录与显示](boards/qemu_setup.md) · [应用开发](../pkg/devkit/README.md)

本页针对 QEMU virt 的 `native-shell`、`control-demo` 和 `control-shared`。以下命令都在登录后的 `turingos>` 提示符执行。不同板型的 Shell 可用命令和服务权限可能不同。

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
| 任务与日志 | `list_tasks`、`top`（按 `q` 退出）、`dmesg` |
| 网络 | `ifconfig`、`ping`、`nslookup`、`tcpecho` |
| 观察模拟控制进程 | 在两个控制入口中执行 `run rtstat`。用 `svc restart temp0` 重启温度驱动后，再检查 `instance` 和 `stale_handles` |

Shell 支持历史记录、方向键、Tab 补全、引号和转义。内建命令直接操作会话。独立工具由 spawnd 从 ROM 装载并继承工作目录。[命令表](../pkg/apps/native_shell/server/src/commands.cc)和[开发镜像模块清单](../conf/profiles/dev/modules.list)分别列出内建命令和随镜像打包的程序。

## 管道与文件

```sh
echo hello | cat >/tmp/message
echo world >>/tmp/message
cat /tmp/message
```

独立程序可以组合 `|`、`<`、`>`、`>>`。`/tmp` 是进程间共享的 2 MiB 内存盘，重启后清空。`/ext4` 对应开发磁盘。新程序通过 `REQUIRES_LIBS += task_io` 和 `LDFLAGS += -u task_io_init` 接入标准输入输出管道和 IPv4 TCP 客户端 socket。访问 ext4、共享 `/tmp` 或 `/data` 时还需链接 `ext4_client` 和 `-u ext4_client_module_init`。

## 安装应用和授权

以下示例会在开发盘安装一个测试程序，并授予访问应用数据目录的权限。

```sh
app install logger v1 /rom/exectest data
app status logger
run app run logger --caps /data/log
```

- `app install NAME VERSION FILE` 支持本架构的 ELF 和导出 `main` 的 WASM，单文件上限为 4 MiB。可加 `sha256=HEX` 校验摘要。
- 安装的 ELF 默认不获得可选服务权限，可授予 `net`、`tmp`、`data`。`data` 暴露 `/data`，对应磁盘上的 `/ext4/data`。
- 有上一份通过校验的版本时，用 `app rollback NAME` 回滚。WASM 通过 WAMR 运行。[SDK 指南](../pkg/devkit/README.md)介绍如何构建程序和准备开发盘。

## 服务管理

`svc restart temp0` 会重启测试温度服务。验证重启、网络回显、应用授权和回滚可在宿主机运行[系统服务回归](../tests/qemu/ci_system_services.py)。脚本使用独立临时磁盘。
