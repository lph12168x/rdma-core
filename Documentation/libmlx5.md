# libmlx5 入门技术文档

本文档面向初次接触 RDMA 或 rdma-core 的开发者，介绍 **libmlx5** —— NVIDIA（原 Mellanox）ConnectX 系列网卡在 Linux 用户态的 verbs provider 库。

## 1. libmlx5 是什么

**libmlx5** 是 [rdma-core](https://github.com/linux-rdma/rdma-core) 项目中的一个 **libibverbs provider**，对应内核驱动 `mlx5_ib.ko`。它负责在用户态实现 InfiniBand/RoCE Verbs API，并与 ConnectX 硬件的数据通路对接。

| 层次 | 组件 | 说明 |
|------|------|------|
| 应用 | 用户程序 | 调用 `ibv_*` 或 `mlx5dv_*` API |
| 通用层 | **libibverbs** | 设备发现、上下文管理、抽象 Verbs 接口 |
| Provider 层 | **libmlx5** | ConnectX 专用实现（QP/CQ/MR、DevX、Flow 等） |
| 内核 | **mlx5_ib** + **ib_uverbs** | 内核 RDMA 子系统，通过 ioctl/mmap 与用户态通信 |
| 硬件 | ConnectX / BlueField | HCA（Host Channel Adapter） |

典型设备节点：

- `/dev/infiniband/uverbsN` —— 通用 Verbs 设备
-  sysfs：`/sys/class/infiniband/mlx5_N`

安装后，动态库通常位于 `libmlx5.so`（Debian/Ubuntu 包名 `ibverbs-providers` 或 `libmlx5-1`）。

## 2. 为什么需要 libmlx5

libibverbs 的设计目标是 **跨厂商可移植**：同一套 `ibv_post_send()`、`ibv_create_qp()` 等接口可运行于 mlx5、bnxt、efa 等不同 provider。这种抽象带来一定性能开销（分支、锁、结构转换）。

对于追求极致延迟/吞吐的应用（如 DPDK、SPDK、高性能存储、AI 训练通信库），libmlx5 提供了 **Direct Verbs（mlx5dv）** 接口：

- 绕过 libibverbs 数据通路的通用逻辑
- 直接构造 mlx5 格式的 WQE/CQE
- 通过 BlueFrame（BF）寄存器或 doorbell 记录向硬件提交工作请求
- 应用自行管理并发与锁策略

> 从 Connect-IB 起的所有 Mellanox/NVIDIA ConnectX 系列设备均实现 mlx5 架构，因此 mlx5dv 在 ConnectX 家族内仍保持较好的硬件可移植性。

## 3. 源码结构概览

libmlx5 源码位于 `providers/mlx5/`：

```
providers/mlx5/
├── mlx5.c          # Provider 注册、设备匹配、上下文分配
├── verbs.c         # 标准 ibverbs 操作实现（QP/CQ/MR/Flow 等）
├── qp.c            # 队列对：WQE 构建、post_send/recv
├── cq.c            # 完成队列：CQE 轮询与 arm
├── srq.c           # 共享接收队列
├── buf.c           # 缓冲区管理
├── dbrec.c         # Doorbell 记录
├── mlx5.h          # 内部核心数据结构
├── mlx5dv.h        # 对外 Direct Verbs 公共头文件
├── mlx5_ifc.h      # 硬件 PRM（Protocol Reference Manual）结构定义
├── mlx5_vfio.c     # VFIO 直通模式支持
├── dr_*.c          # Direct Rule：软件 Flow Steering 引擎
├── wqe.h           # WQE 布局与辅助宏
├── libmlx5.map     # 导出符号版本控制
└── man/            # mlx5dv API 手册页
```

### 3.1 Provider 注册机制

libmlx5 通过 `PROVIDER_DRIVER` 宏向 libibverbs 注册：

```c
static const struct verbs_device_ops mlx5_dev_ops = {
    .name = "mlx5",
    .match_table = mlx5_hca_table,   // PCI Vendor/Device ID 匹配表
    .alloc_device = mlx5_device_alloc,
    .alloc_context = mlx5_alloc_context,
    ...
};
PROVIDER_DRIVER(mlx5, mlx5_dev_ops);
```

`mlx5_hca_table` 列出了支持的 PCI 设备，包括 ConnectX-4/5/6/7/8/9、BlueField 等。libibverbs 在加载 provider 时会根据 sysfs 中的 PCI 信息选择对应 `.so`。

### 3.2 核心内部对象

| 结构体 | 作用 |
|--------|------|
| `struct mlx5_device` | 设备级信息（页大小、ABI 版本） |
| `struct mlx5_context` | 上下文：UAR 映射、BF 寄存器、DevX 能力 |
| `struct mlx5_qp` | 队列对：Send/Recv WQE 环、doorbell |
| `struct mlx5_cq` | 完成队列：CQE 环、压缩 CQE 支持 |
| `struct mlx5_mr` | 内存区域：LKey、ICM 映射 |

类型转换宏（如 `to_mctx()`、`to_mqp()`）用于从通用 `ibv_*` 对象获取 mlx5 私有扩展。

## 4. 两套 API：标准 Verbs 与 mlx5dv

### 4.1 标准 libibverbs API

适合大多数应用，与厂商无关：

```c
#include <infiniband/verbs.h>

struct ibv_device **dev_list = ibv_get_device_list(NULL);
struct ibv_context *ctx = ibv_open_device(dev_list[0]);
struct ibv_pd *pd = ibv_alloc_pd(ctx);
struct ibv_mr *mr = ibv_reg_mr(pd, buf, size, IBV_ACCESS_LOCAL_WRITE);
// ibv_create_qp / ibv_post_send / ibv_poll_cq ...
```

libmlx5 在 `verbs.c` 中实现 `verbs_context_ops` 回调表（见 `mlx5_ctx_common_ops`），将上述调用映射到 mlx5 硬件操作。

### 4.2 mlx5dv Direct Verbs API

适合性能敏感路径，需链接 `-lmlx5` 并包含 `<infiniband/mlx5dv.h>`：

```c
#include <infiniband/verbs.h>
#include <infiniband/mlx5dv.h>

if (!mlx5dv_is_supported(dev_list[0]))
    /* 非 mlx5 设备 */;

struct ibv_context *ctx = ibv_open_device(dev_list[0]);
// 或启用 DevX：mlx5dv_open_device() + MLX5DV_CONTEXT_FLAGS_DEVX

struct mlx5dv_context attrs;
attrs.comp_mask = MLX5DV_CONTEXT_MASK_CQE_COMPRESION;
mlx5dv_query_device(ctx, &attrs);

struct ibv_qp *qp = ibv_create_qp(pd, &qp_init_attr);
struct mlx5dv_qp dvqp;
struct mlx5dv_obj obj = { .qp = &dvqp };
obj.comp_mask = MLX5DV_OBJ_QP;
mlx5dv_init_obj(&obj, 1);   // 获取 QP 内部 buf、dbrec 等

// 直接写 WQE 并敲 doorbell（见 mlx5dv_wr_post）
```

**重要约定**（见 `man mlx5dv(7)`）：

- 使用 Direct Verbs 后，数据通路的锁由应用自行管理
- 同一 QP 上不应混用 Direct 与非 Direct 数据通路

### 4.3 主要 mlx5dv 能力域

| 能力 | 典型 API | 用途 |
|------|----------|------|
| 设备查询 | `mlx5dv_query_device` | CQE 压缩、Striding RQ、加密卸载等 |
| 对象内省 | `mlx5dv_init_obj` | 获取 QP/CQ/MR 内部布局 |
| 快速发包 | `mlx5dv_wr_post` | 批量提交 WQE |
| DevX | `mlx5dv_devx_*` | 直接下发固件命令，创建任意硬件对象 |
| Flow | `mlx5dv_create_flow*` | 硬件/软件流表与动作 |
| DR | `mlx5dv_dr_*` | 软件 Flow Steering（`dr_*.c`） |
| 加密 | `mlx5dv_crypto_*` | 内联加密引擎 |
| 时间戳 | `mlx5dv_get_clock_info` | 高精度 HCA 时钟 |

完整 API 列表见 `providers/mlx5/man/` 目录及 `libmlx5.map` 中的版本化导出符号。

## 5. 数据通路核心概念

### 5.1 WQE 与 Doorbell

mlx5 发送路径的基本单位是 **WQE（Work Queue Element）**，按 **Building Block（BB，16 字节）** 对齐。常见段：

- **Ctrl Segment** —— opcode、QP 号、数据段数量
- **Data Segment** —— 本地地址、LKey、长度
- **RDMA Segment** —— 远端地址、RKey（RDMA Read/Write/Atomic）

应用或 provider 将 WQE 写入 QP 的 Send Queue 环缓冲区，然后更新 **Doorbell Record** 并写 **BlueFrame（BF）寄存器** 通知硬件。`qp.c` 中的 `mlx5_post_send()` 负责标准路径的 WQE 构建；mlx5dv 允许应用跳过这层直接写环。

### 5.2 CQE 与完成处理

硬件完成工作后写入 **CQE（Completion Queue Entry）** 到 CQ 环。libmlx5 支持：

- **CQE Version V0/V1** —— 不同布局与压缩格式
- **CQE Compression** —— 多个完成合并，降低 PCIe 流量
- **Error CQE** —— 可通过 `MLX5_CQ_PREFIX` 等调试选项追踪

`cq.c` 实现 `mlx5_poll_cq()`；高性能场景可用 `mlx5dv` 内联 poll 函数。

### 5.3 UAR 与 BF 寄存器

**UAR（User Access Region）** 是 mmap 到用户空间的 MMIO 区域，包含 doorbell 寄存器。每个上下文可分配多个 UAR（`MLX5_MAX_UARS`），多线程场景下可绑定不同 UAR 以减少缓存行竞争。

### 5.4 内存注册

`ibv_reg_mr()` / `mlx5dv_devx_umem_reg()` 将用户虚拟地址注册到 HCA，获得 **LKey** 供 WQE 引用。支持：

- 普通内存、Huge Page
- **DMA-BUF**（`mlx5dv_reg_dmabuf_mr`）— GPU 等设备的零拷贝
- **DevX UMEM** — DevX 对象专用的内存句柄

## 6. DevX：直接访问固件

**DevX（Device Commands）** 允许用户态构造 mlx5 固件命令（PRM 格式，定义于 `mlx5_ifc.h`），创建和管理标准 Verbs 未暴露的对象：

```c
struct mlx5dv_devx_umem_in umem_in = {};
umem_in.addr = buf;
umem_in.size = size;
struct mlx5dv_devx_umem *umem = mlx5dv_devx_umem_reg(ctx, &umem_in);

uint32_t in[DEVX_ST_SZ_DW(create_flow_table_in)] = {};
uint32_t out[DEVX_ST_SZ_DW(create_flow_table_out)] = {};
DEVX_SET(create_flow_table_in, in, opcode, MLX5_CMD_OP_CREATE_FLOW_TABLE);
struct mlx5dv_devx_obj *obj = mlx5dv_devx_obj_create(ctx, in, sizeof(in), out, sizeof(out));
```

DevX 典型用途：高级 Flow 表、EQ（Event Queue）、自定义 QP 属性、E-Switch 管理等。使用 DevX 上下文需通过 `mlx5dv_open_device()` 并设置 `MLX5DV_CONTEXT_FLAGS_DEVX`。

## 7. Flow Steering 与 DR 子系统

ConnectX 支持将报文匹配并执行动作（转发、修改头、计数、Encap/Decap 等）。libmlx5 提供两层实现：

1. **硬件 Flow API** —— `mlx5dv_create_flow_matcher` / `mlx5dv_create_flow`
2. **DR（Direct Rule）** —— `dr_*.c` 实现的软件 Flow Steering 引擎

DR 子系统组件：

| 模块 | 文件 | 功能 |
|------|------|------|
| Domain | `dr_domain.c` | Flow 域（NIC RX/TX、FDB E-Switch） |
| Table / Matcher | `dr_table.c`, `dr_matcher.c` | 流表与匹配规则 |
| STE | `dr_ste*.c` | Steering Entry 构建（多硬件版本） |
| Action | `dr_action.c` | 修改头、Encap、计数等动作 |
| Rule | `dr_rule.c` | 规则安装与同步 |
| DevX 辅助 | `dr_devx.c` | 查询 vport、下发硬件命令 |

DR 广泛用于 Open vSwitch、OpenFlow、Kubernetes CNI 等需要灵活报文转发的场景。

## 8. 其他重要特性

### 8.1 VFIO 模式

`mlx5_vfio.c` 支持通过 VFIO 直通访问设备，适用于虚拟化或需要绕过标准 uverbs 路径的场景。提供 `mlx5dv_vfio_*` 系列 API。

### 8.2 多路径与 LAG

ConnectX 支持 **LAG（Link Aggregation）** 与多端口调度，`mlx5dv_modify_qp_lag_port` 等 API 可控制 QP 与端口的绑定关系。

### 8.3 动态连接（DC/DCI/DCT）

**Dynamic Connection** 允许大规模 RC 连接场景下复用 QP 资源：

- **DCT（Dynamic Connection Target）** —— 被动端模板
- **DCI（Dynamic Connected Interface）** —— 主动端，带 Stream 多路复用

相关创建接口见 `mlx5dv_create_qp` 与 `mlx5dv_dci_stream_id_reset`。

### 8.4 加密与完整性

较新硬件支持：

- **Inline Crypto** —— AES-XTS 等（`mlx5dv_crypto_*`）
- **T10-DIF / CRC Signature** —— 存储场景数据完整性（`mlx5dv_wr_set_mkey_sig_*`）

## 9. 构建与调试

### 9.1 构建 libmlx5

在 rdma-core 根目录：

```sh
bash build.sh
# 产物：build/lib/libmlx5.so
```

CMake 选项：

- `MLX5_DEBUG=TRUE` —— 启用运行时调试日志
- `MLX5_MW_DEBUG=TRUE` —— 额外的 Memory Window 校验

### 9.2 调试手段

| 方法 | 说明 |
|------|------|
| `VERBS_LOG_LEVEL` / `VERBS_LOG_FILE` | libibverbs 通用日志（见 `Documentation/libibverbs.md`） |
| `MLX5_DEBUG` 编译 | 启用 `mlx5_dbg()` 宏 |
| `mlx5dv_dump` | 导出设备/QP 状态 |
| LTTng | 启用 `ENABLE_LTTNG` 时编译 `mlx5_trace.c` |
| Pyverbs 测试 | `tests/test_mlx5_*.py` 覆盖各特性 |

### 9.3 权限与环境

- 确保对 `/dev/infiniband/uverbsN` 有读写权限
- `ulimit -l`（locked memory）需足够大，否则 MR 注册失败
- 设备名通常为 `mlx5_0`、`mlx5_1` 等，可用 `ibv_devices` 或 `rdma link` 查看

## 10. 学习路径建议

1. **理解 RDMA 基础** —— QP、CQ、MR、PD、Verbs 语义（`Documentation/libibverbs.md`）
2. **跑通标准 Verbs 样例** —— rdma-core 中 `libibverbs/examples/`
3. **阅读 `mlx5dv.h` 与 `man mlx5dv(7)`** —— 了解 Direct Verbs 设计意图
4. **用 Pyverbs 实验** —— `Documentation/pyverbs.md`，设备名填 `mlx5_0`
5. **阅读测试用例** —— `tests/test_mlx5_*.py` 是功能与用法的重要参考
6. **深入数据通路** —— `qp.c`、`cq.c`、`wqe.h`
7. **Flow/DevX 进阶** —— `dr_*.c`、`mlx5_ifc.h`、内核 `mlx5-abi.h`

## 11. 参考资源

| 资源 | 位置 |
|------|------|
| mlx5dv 手册页 | `providers/mlx5/man/` |
| 公共头文件 | `providers/mlx5/mlx5dv.h`、`infiniband/mlx5_api.h` |
| 内核 ABI | `kernel-headers/rdma/mlx5-abi.h` |
| Pyverbs mlx5 绑定 | `pyverbs/providers/mlx5/` |
| 符号版本策略 | `Documentation/versioning.md` |
| 上游仓库 | https://github.com/linux-rdma/rdma-core |

---

*本文档基于 rdma-core 源码整理，适用于 libmlx5 provider 的架构理解与入门开发。*
