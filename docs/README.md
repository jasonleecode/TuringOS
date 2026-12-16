# TuringOS 文档

第一次运行请从[根目录快速开始](../README.md#在-qemu-启动并打开桌面)进入。已有镜像时，在宿主机启动 `./run_qemu_virt.sh --cfg native-shell --gtk`，在串口登录后输入 `run lvgl-desktop &`。

## 按任务查找

| 任务 | 阅读入口 |
|---|---|
| 配置 QEMU、登录、图形显示、网络和磁盘 | [QEMU ARM virt](boards/qemu_setup.md) |
| 启动程序、使用管道、管理后台任务与安装应用 | [Native Shell](shell_guide.md) · [应用开发与示例](../pkg/devkit/README.md) |
| 找源码、编译单包、排查增量构建 | [源码布局与构建](architecture/source-layout.md) |
| 新增启动项、模块或进程权限 | [启动配置](architecture/boot-entry-config.md) · [产品清单](../conf/products.json) |
| 理解实时任务与桌面如何共存 | [系统架构与 CPU 分配](architecture/architecture.md) |
| 复现优先级反转、锁交接和 IPC 继承 | [同核竞争](architecture/rt-policy.md) · [跨核服务与线程恢复](architecture/rt-service.md) |
| 查看测试命令、历史数据和验收条件 | [实时验证与构建复测](architecture/rt-validation.md) · [性能测试规划](benchmark-plan.md) · [初期硬实时评估](hard-realtime-assessment.md) |
| 准备 BeagleBone Black | [板级配置与镜像检查](boards/beaglebone_black.md) · [硬件验收](boards/bbb-rt.md) · [GPIO 实验台](architecture/rt-validation.md#bbb-实验台的时间合同) |
| 确定下一阶段工作 | [当前待办与验收条件](todo.md) · [架构路线图](architecture/qnx-roadmap.md) |

## 实时实验怎么选

| 入口 | 可以验证 | 范围限制 |
|---|---|---|
| `control-demo`、`control-shared` | 桌面与普通服务运行时的周期响应、驱动重启和状态授权 | 控制线程分别在 CPU 1 和 CPU 0，均通过托管通道访问 CPU 0 的模拟温度设备 |
| [`control-recovery`](architecture/rt-validation.md#整机故障注入) | 客户端失联、驱动完成读取后退出、迟到回复和稳态资源 | 自动注入故障，独立实验内核和测试程序，仅用于验证 |
| `rt-policy` | 同核竞争、显式 IPC 继承、固定窗口采样、虚拟中断路由 | 显式登记的受信任线程 |
| `rt-service` | 失联超时、持锁跨核迁移、预算补充和线程消失 | 独立实验内核和静态服务表，整进程重启在两个控制入口验证 |
| `bbb-rt-gpio` | 外部输入到输出的板级响应 | 需要实体板和独立采集设备，目前只有构建及采集工具验证 |

## 设计与历史记录

以下材料保留方案取舍、覆盖范围和当时的实现状态。当前启动参数和验证结果以本页上方的指南为准。

- **进程与 IPC**　[Shell 装载设计](design/shell-exec-design.md) · [spawnd 设计](design/spawn-server-design.md) · [退出通知和回复槽](design/l4-ipc-exit-ipc.md)
- **设备与存储**　[devfs](design/devfs-design.md) · [ext4](design/ext4-implementation-plan.md) · [帧缓冲驱动](design/fb-drv-design.md)
- **评审**　[系统架构、布局和构建](reviews/architecture-review-2026-12.md) · [项目审查与修复记录](reviews/project-review.md)
- **归档**　[历次待办与故障记录](archive/todo.md) · [早期模块清单](archive/modules.md) · [协作提示原稿](archive/prompt.txt)
