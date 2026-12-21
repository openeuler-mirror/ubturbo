# UBTurbo安装指南

## 适用范围

本文说明从源码构建UBTurbo、生成RPM、安装运行文件以及验证部署。使用完整的内存迁移能力还必须安装SMAP；仅编译UBTurbo单元测试不要求加载SMAP内核模块。

## 环境要求

| 项目       | 要求                           |
| ---------- | ------------------------------ |
| CPU架构   | aarch64                        |
| 操作系统   | openEuler；推荐24.03 LTS系列 |
| 构建系统   | CMake 3.22或更高版本          |
| 语言标准   | C++17 / C11                    |
| 内核开发包 | 构建SMAP时与运行内核严格匹配 |

安装基础依赖：

```bash
sudo dnf install -y make gcc gcc-c++ cmake ninja-build dos2unix chrpath \
    patchelf libboundscheck libvirt-devel kernel-devel findutils git
```

生成RPM还需要：

```bash
sudo dnf install -y rpm-build
```

## 获取源码

```bash
git clone https://gitcode.com/openeuler/ubturbo.git
cd ubturbo
git submodule update --init --recursive
dos2unix build.sh
```

## 源码构建

Release构建：

```bash
./build.sh
```

默认Release产物位于：

- `dist/release/bin/ub_turbo_exec`
- `dist/release/lib/libubturbo_client.so`
- `dist/release/conf/ubturbo.conf`
- `dist/release/conf/ubturbo_plugin_admission.conf`

## 构建RPM

```bash
./build.sh ubturbo
./build.sh ubturbo-rmrs
```

RPM打包以仓库根目录的`ubturbo.spec`为准，通过`rpmbuild`构建，不再使用CPack。产物位于根目录`output/`：`ubturbo-*.aarch64.rpm`是主框架包，`ubturbo-rmrs-*.aarch64.rpm`是依赖主框架的RMRS插件包。不要在自动化脚本中硬编码完整RPM文件名，应使用实际构建产物。

安装前检查包信息：

```bash
rpm -qpi <RPM_FILE>
sudo rpm -Uvh output/ubturbo-*.aarch64.rpm output/ubturbo-rmrs-*.aarch64.rpm
```

在线安装时同时指定主框架和RMRS插件，包管理器会处理二者依赖：

```bash
sudo dnf install -y ubturbo ubturbo-rmrs
```

## 安装SMAP

SMAP 是 UBTurbo 的必装组件，包含 `libsmap.so`、udev 规则与统一的内核模块 `smap.ko`（由`src/kernel` 构建，内含扫描与迁移两部分）。启动时缺少 `libsmap.so` 不会导致服务启动失败：
服务降级启动（日志提示 `libsmap.so not available at startup`），SMAP 相关 IPC 接口在首次请求时自动补充加载该库；若届时仍缺失，请求返回失败，内存迁移能力不可用，补装后无需重启服务。
推荐通过配套 RPM 安装；需要从源码构建时，参见 [SMAP 文档](../smap/README.md)。

**子包说明**

内核模块包按`-dkms` / `-kmod`成对交付（二选一安装），安装时自动完成模块编译（dkms方式）、部署与depmod，无需手工insmod / 写入`/etc/depmod.d/`配置：

| 子包 | 内容 | 安装路径与行为 |
| ---- | ---- | -------------- |
| `ubturbo-smap` | SMAP用户态库`libsmap.so`与udev规则`99-smap.rules` | `/usr/lib64/`、`/etc/udev/rules.d/`；不含内核模块 |
| `ubturbo-smap-dkms`（推荐） | SMAP内核模块源码树（`src/kernel`，另含其依赖的上层`src/common.h`）与`dkms.conf` | 安装至`/usr/src/ubturbo-smap-<版本>/`；安装时dkms对当前内核自动编译并部署至`/lib/modules/<内核版本>/updates/`，内核升级后dkms autoinstall自动重新编译 |
| `ubturbo-smap-kmod` | 构建机`kernel-devel`预编译的`smap.ko` | 安装至`/lib/modules/<内核版本>/extra/`，需与运行内核版本一致 |

> [!NOTE] 说明
> `-dkms`包内不含任何`.ko`，编译失败会导致整体安装失败（由dnf回滚）。
> 两种方式路径隔离（depmod优先`updates/`），可共存，同一家族建议二选一。

**安全风险提示（DKMS）**

> DKMS 方式会在内核升级时由 root 自动重新编译并安装内核模块，编译输入包括`/usr/src/ubturbo-smap-<版本>/`下的 `dkms.conf` 与全部内核模块源码，以及`/var/lib/dkms/`下的构建目录。若这些文件或目录可被非 root 账户写入，攻击者即可篡改源码或`dkms.conf`（如改写 `MAKE[0]`、`PRE_BUILD`、`POST_BUILD`等指令），在内核升级或 `dkms autoinstall` 时以 root 身份编译并加载恶意模块，直接取得内核态权限，实现本地提权与内核级 rootkit 持久化。
>
> 安装后建议定期用`rpm -V ubturbo-smap-dkms`校验完整性；若无需随内核自动重编译，建议改用预编译的`ubturbo-smap-kmod`。

**安装步骤**

1. 查询是否已安装（应包含ubturbo-smap及ubturbo-smap-dkms或ubturbo-smap-kmod）。

    ```bash
    rpm -qa | grep '^ubturbo-smap'
    ```

2. 在线安装。
   * 方式一：DKMS。

     ```bash
     sudo dnf install -y ubturbo-smap ubturbo-smap-dkms
     ```

   * 方式二：预编译。

     ```bash
     sudo dnf install -y ubturbo-smap ubturbo-smap-kmod
     ```

3. 或安装本地RPM。

    ```bash
    sudo rpm -Uvh output/ubturbo-smap-*.aarch64.rpm
    ```

4. 加载SMAP内核模块（包安装后经depmod注册，按名称解析，无需进入ko所在目录）。

    ```bash
    sudo modprobe smap
    ```

**运行配置**

* 远端扫描模式由`/opt/ubturbo/conf/smap/smap_strategy.conf`中的`smap.remote.scan.mode`控制：

    * `0`为纯软扫描。
    * `1`为软硬结合（默认）。
    * `2`为纯硬扫描。
* 硬件判热仅鲲鹏950机型支持，硬件不可用时自动降级为纯软扫描；运行期可通过配置切换，无需重插模块。
* 页面类型由`ubturbo_smap_start(pageType)`指定，`0`为4K，`1`为2M，与模块加载解耦。
* 加载后提供`/dev/smap_scan_dev`和`/dev/smap_migrate_dev`两个SMAP主设备节点，由udev配置为`ubturbo:ubturbo`、0600权限。
* 使用dkms方式时，可通过`dkms status`查看模块源码树的编译/安装状态。

**卸载**

卸载前停止所有SMAP使用者；包卸载脚本会自动卸载模块（`modprobe -r smap`），dkms方式还会执行`dkms remove`清理源码树与已编译模块：

```bash
sudo modprobe -r smap
```

## 安装开发头文件（devel 子包）

开发头文件按归属拆分为独立子包，均安装至 `/usr/include/ubturbo/`：

| 子包 | 内容 | 说明 |
| ---- | ---- | ---- |
| `ubturbo-devel` | `turbo_def.h`、`turbo_ipc_client.h`、`turbo_serialize.h`、`turbo_conf.h`、`turbo_ipc_server.h`、`turbo_logger.h` | 核心客户端 SDK 头 + 守护进程内部头（进程内插件开发用），依赖主框架包 |
| `ubturbo-rmrs-devel` | `turbo_rmrs_interface.h` | rmrs 客户端接口数据契约 |
| `ubturbo-ucache-devel` | `turbo_ucache_interface.h` | ucache 客户端接口数据契约 |
| `ubturbo-smap-devel` | `smap_interface.h` | smap 客户端 IPC 消息契约 |

三个插件 devel 子包均依赖同版本 `ubturbo-devel`；ubdma 无对外客户端头文件，不提供 devel 子包。其中 `turbo_conf.h` / `turbo_ipc_server.h` / `turbo_logger.h` 面向进程内插件开发：符号仅由`ub_turbo_exec` 导出，插件在 dlopen 时从宿主解析，须与守护进程同版本构建，不用于外部客户端链接。
外部进程只需安装 `ubturbo-devel` 并链接 `libubturbo_client.so`；调用插件接口时按需补装对应插件devel 子包：

```bash
sudo dnf install -y ubturbo-devel ubturbo-rmrs-devel
```

## 关闭冲突的内存管理机制

启动SMAP前，必须关闭以下两项可能干扰SMAP的内存管理机制。

**关闭NUMA Balance**

1. 启动SMAP前必须关闭Linux的NUMA Balance：

    ```bash
    sudo sysctl -w kernel.numa_balancing=0
    sysctl kernel.numa_balancing
    ```

2. NUMA Balance会根据页面访问情况自动调整页面所在的NUMA节点。若保持开启，它可能将SMAP已经迁移到远端NUMA的页面再次迁回本地，导致迁移比例无法稳定，并干扰冷热识别和性能测试结果。
3. 生产环境应通过系统配置持久化该设置，确保服务重启后仍为`kernel.numa_balancing = 0`。

**确保Linux DAMON（Data Access MONitor）未运行**

DAMON与SMAP都会采集内存访问特征，同时扫描同一进程或地址空间时会产生额外开销，并可能相互干扰扫描周期及冷热判断。

1. 先检查DAMON管理接口和DAMON reclaim状态：

    ```bash
    grep -H . /sys/kernel/mm/damon/admin/kdamonds/*/state 2>/dev/null || true
    cat /sys/module/damon_reclaim/parameters/enabled 2>/dev/null || true
    ```

2. 若存在运行中的kdamond，停止所有DAMON使用者后将其关闭：

    ```bash
    for state_file in /sys/kernel/mm/damon/admin/kdamonds/*/state; do
        test -e "$state_file" || continue
        echo off | sudo tee "$state_file"
    done

    if test -e /sys/module/damon_reclaim/parameters/enabled; then
        echo N | sudo tee /sys/module/damon_reclaim/parameters/enabled
    fi
    ```

3. 注意事项：

   * 不同内核版本的DAMON sysfs路径可能不同。
   * 若系统通过其他服务或工具启动DAMON，还应停止对应服务，并确认测试期间没有新的DAMON监控上下文被创建。
   * 内核未启用DAMON时相关路径不存在，检查命令会直接跳过。

## 配置并启动

默认不启用任何插件。先按[配置参考](ubturbo_configuration.md)检查插件共享库和配置，再修改`/opt/ubturbo/conf/ubturbo_plugin_admission.conf`。

RPM安装场景使用systemd：

要使用内存迁移能力，须完成 SMAP 包安装和驱动加载；缺少 `libsmap.so` 时服务可降级启动，SMAP 接口在首次请求时尝试补充加载。

```bash
sudo systemctl start ubturbo
systemctl status ubturbo
```

源码构建场景可在保持`bin/`、`lib/`、`conf/`相对布局的前提下运行：

```bash
cd dist/release/bin
./ub_turbo_exec
```

## 验证

```bash
rpm -qa | grep '^ubturbo'
lsmod | grep '^smap'
systemctl status ubturbo
```

同时检查日志中是否出现配置解析、SMAP加载、插件加载或UDS监听失败。服务启动成功只表明进程完成初始化，不代表业务PID、远端NUMA容量或外部资源管理链路已经可用。

## 容器说明

`docker/ubturbo.Dockerfile`和`docker/run_verify.sh`用于构建验证环境。SMAP涉及宿主机内核模块、设备节点和特权操作，容器部署不能隔离这些宿主机依赖。生产环境不得直接照搬验证脚本中的宽权限设置。

可以直接拉取预构建的验证镜像，或使用仓库中的Dockerfile构建：

```bash
docker pull swr.cn-north-4.myhuaweicloud.com/ubscore/ubturbo:24.03-lts
docker build -f docker/ubturbo.Dockerfile -t ubturbo-build:24.03-lts .
```

GoogleTest和mock测试桩框架来自源码子模块，无需作为系统包预装。覆盖率报告依赖openEuler官方仓库未提供的lcov工具链，需要使用时应另行安装。

## 卸载

先停止服务和所有SMAP调用者，再卸载软件包和内核模块：

```bash
sudo systemctl stop ubturbo
sudo rpm -e ubturbo-smap ubturbo-rmrs ubturbo
```

是否删除`/opt/ubturbo/conf`、日志和`/dev/shm`状态文件应由数据保留策略决定，不应在卸载脚本外直接递归删除整个目录。
