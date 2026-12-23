<h1 style="text-align:center"><img src="docs/images/ubturbo-logo.png" alt="UBTurbo" width="50%" /></h1>

<div style="text-align:center">

面向openEuler的节点内资源管理与多级内存调度框架

[![License](https://img.shields.io/badge/license-MulanPSL--2.0-orange.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-openEuler%20aarch64-blue.svg)](./README.md#-软件硬件配套说明)
[![Language](https://img.shields.io/badge/language-C%20%7C%20C%2B%2B-lightgrey.svg)](CMakeLists.txt)

[简体中文](README.md) | [English](README_EN.md)

</div>

## 🔄 Latest News

- `[2026/08]` 支持通过监控远端内存带宽自适应调整冷热页面交换。
- `[2026/06]` 支持多本地NUMA、容器远端迁远端与4KB硬件扫描。
- `[2026/05]` 支持大规格TB级虚机的管理。
- `[2026/04]` 支持UBDMA远端迁移。
- `[2026/02]` 支持虚机多远端NUMA迁移。
- `[2026/01]` 适配硬件判热模块。

## 🎉 概述

UBTurbo是一款开源的节点内资源管理框架，面向openEuler aarch64服务器。其设计目的与核心思想是：

- **通用能力统一承载**：由守护进程统一提供配置、日志、生命周期、插件管理和节点内通信能力。
- **资源能力插件化**：RMRS、UCache等组件以动态库形式按需加载，业务能力与框架独立演进。
- **多级内存协同调度**：组合RMRS的迁移决策和SMAP的页面扫描、迁移能力，管理本地与远端NUMA内存。

![UBTurbo architecture](docs/images/ubturbo-architecture.svg)

UBTurbo架构图中的模块组成如下：

- **Client SDK**：以 `libubturbo_client.so` 向外部进程提供调用接口，完成请求序列化和结果解析。
- **IPC**：基于Unix Domain Socket接收节点内请求，将服务名分发到对应处理函数。
- **Plugin Manager**：读取插件准入配置，通过 `dlopen`、`dlclose` 管理插件生命周期。
- **Config & Log**：为主进程和插件提供统一配置读取与分级日志能力。
- **RMRS**：面向虚机和容器场景生成并执行内存迁移决策。
- **SMAP**：通过用户态策略与内核模块识别冷热页面并执行页面迁移。
- **UCache & UBDMA**：分别提供进程Page Cache比例控制和DMA页面迁移相关扩展能力。

典型场景中，集群资源管理中心通过Client SDK向RMRS下发本地内存迁移请求；RMRS根据资源状态形成决策得出业务PID的内存迁出量，调用SMAP能力完成页面扫描和迁移。整个过程由UBTurbo统一管理配置、日志、服务注册与进程生命周期。

## 🧩 核心特性

- **插件化资源管理**

  UBTurbo根据 `ubturbo_plugin_admission.conf` 发现和加载动态库。插件通过统一入口完成初始化、IPC服务注册和资源释放，可在不修改主进程职责的情况下独立开发、部署和演进。
- **节点内可靠通信**

  Client SDK通过UDS调用主进程和插件注册的服务。服务端完成请求解码、服务查找、处理函数调用及结果返回。该通道不监听网络端口，其访问边界由本机账号、用户组和socket文件权限控制。
- **多级内存扫描与迁移**

  SMAP识别页面冷热，并在本地或远端NUMA节点之间迁移页面。`pageType=0` 表示4kB页面模式，`pageType=1` 表示2MB页面模式。RMRS可结合容量、冷热信息和业务约束执行迁出、迁回与回滚。
- **统一基础设施**

  框架按依赖顺序启动配置、日志、SMAP、插件和IPC，并在退出时释放资源。异步日志、配置读取和Client SDK可被主进程及各插件复用，减少重复实现。

## 🔍 目录结构

```text
├── 3rdparty/              # 第三方源码依赖
├── conf/                  # 主进程与插件配置
├── docs/                  # 安装、使用、开发、API与组件文档
│   ├── images/            # 项目级架构图
│   ├── rmrs/              # RMRS文档
│   ├── smap/              # SMAP文档
│   ├── ubdma/             # UBDMA文档
│   └── ucache/            # UCache文档
├── include/               # 公共头文件
├── plugins/               # RMRS、SMAP、UBDMA、UCache
├── src/                   # 框架、IPC、SDK与公共模块源码
├── test/                  # UBTurbo与RMRS单元测试
├── tools/ubturbo_ipc/     # Python IPC客户端
├── CMakeLists.txt
├── build.sh
└── README.md
```

## 🚀 快速入门

仓库通过 Git 子模块引入 mockcpp 等测试依赖，克隆时需一并初始化子模块，否则单元测试构建会失败：

```bash
git clone --recursive https://gitcode.com/openeuler/ubturbo.git
cd ubturbo
# 已按普通方式克隆时，在仓库根目录补执行：
git submodule update --init --recursive
dos2unix build.sh
```

请访问以下文档获取简易教程。

- [编译安装](docs/zh/ubturbo_installation.md)：介绍依赖准备、源码构建、RPM安装、SMAP加载和服务验证。
- [构建与单元测试](docs/unit_testing.md)：按步骤编译仓库并运行UBTurbo、RMRS和SMAP单元测试。
- [服务使用](docs/user_guide.md)：介绍配置插件、启动服务、检查状态和常见故障处理。
- [样例执行](docs/tutorial.md)：介绍如何调用Client SDK、RMRS与SMAP能力。

## 📑 学习教程

- [功能与架构](docs/architecture.md)：介绍系统边界、组件职责、生命周期和IPC数据流。
- [C/C++ API](docs/zh/ubturbo_api_reference.md)：介绍公共数据类型、客户端、服务端、配置和日志接口。
- [配置参考](docs/zh/ubturbo_configuration.md)：介绍UBTurbo、RMRS、UCache和SMAP配置项。
- [插件开发](docs/developer_guide.md)：介绍开发环境、插件入口、IPC服务注册、测试和提交检查。
- [IPC Python客户端](tools/ubturbo_ipc/README.md)：介绍命令、页面模式和调用安全约束。

## 📦 软件硬件配套说明

- 硬件平台
  - CPU架构：aarch64
  - 内存拓扑：本地/远端NUMA；实际支持范围取决于SMAP驱动和目标硬件
- 操作系统：openEuler 24.03 LTS系列
- CMake >= 3.22
- GCC工具链，支持C++17/C11
- RMRS：`libvirt-devel`

**SMAP交付形态**
使用SMAP能力需提前安装SMAP，包含以下包：

* 用户态包：`ubturbo-smap`。
* 内核模块包（二选一）：
  * `ubturbo-smap-dkms`：源码包，dkms自动编译部署至 `/lib/modules/<内核版本>/updates/`。
  * `ubturbo-smap-kmod`：预编译包，安装至 `extra/`。
* 内核模块已统一为单个 `smap.ko`，经 `modprobe smap` 加载；详见 [安装指南](docs/zh/ubturbo_installation.md) 与 [SMAP文档](docs/smap/README.md)。

## 📌 FAQ

常见问题请参考：[FAQ](docs/faq.md)

## 📝 相关信息

- [安全声明](docs/zh/ubturbo_security_description.md)
- [权限机制迁移说明](docs/zh/ubturbo_capability_migration.md)
- [许可证](LICENSE)
- [第三方开源组件](docs/third_party_components.md)
- [版本说明](docs/zh/release_notes.md)

## 说明

此开源项目非商业产品，仅提供社区支持。
