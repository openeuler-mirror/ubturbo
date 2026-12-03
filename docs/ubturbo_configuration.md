# UBTurbo配置参考

## 配置模型

UBTurbo配置文件安装在`/opt/ubturbo/conf/`。框架配置采用一行一个`key=value`的格式，`#`开头的行是注释。框架根据文件名派生section名，代码通过`section + key`读取配置。

| 文件                              | Section                 | 读取者          |
| --------------------------------- | ----------------------- | --------------- |
| `ubturbo.conf`                  | `ubturbo`             | 主进程          |
| `ubturbo_plugin_admission.conf` | 不适用                  | 插件管理器      |
| `plugin_rmrs.conf`              | `plugin_rmrs`         | RMRS            |
| `plugin_turbo_ucache.conf`      | `plugin_turbo_ucache` | UCache          |
| `smap/smap_strategy.conf`       | 不适用                  | SMAP自有解析器 |

> [!NOTE] 说明
> 
> 除SMAP策略文件的周期读取机制外，不承诺配置热加载。修改后应重启UBTurbo。

## 主进程

`ubturbo.conf`：

```ini
log.level=INFO
```

`log.level`支持`DEBUG`、`INFO`、`WARN`、`ERROR`、`CRIT`。非法值由日志模块回退到默认级别
`INFO`。

## 插件准入

`ubturbo_plugin_admission.conf`的格式是`pluginName=moduleCode`：

```ini
# 默认均不启用
# rmrs=777
# turbo_ucache=778
```

- 模块码必须大于200；较小的值为框架内部模块保留。
- 插件名必须与其配置中`turbo.plugin.name`对应。
- 启用前必须确认共享库和配置文件已安装。当前实现会记录并跳过加载失败的单个插件，守护进程仍可能启动，因此部署验证必须检查日志和插件服务，而不能只检查主进程状态。

## RMRS

`plugin_rmrs.conf`

| 键                     | 类型   | 默认/示例                     | 说明                         |
| ---------------------- | ------ | ----------------------------- | ---------------------------- |
| `turbo.plugin.name`  | string | `rmrs`                      | 插件名                       |
| `turbo.plugin.pkg`   | string | `librmrs_ubturbo_plugin.so` | 共享库名称                   |
| `rmrs.ucache.enable` | bool   | `false`                     | 是否启用RMRS的UCache路径 |

配置读取失败时，`rmrs.ucache.enable`回退为`false`。启用它还要求UCache内核能力已经安装并可用：
`ucache.ko`内核驱动由`ubturbo-ucache-dkms`/`ubturbo-ucache-kmod`子包安装（源码位于
`plugins/smap/src/ucache`），需已加载（`modprobe ucache`）并生成`/dev/ucache`。

## UCache

`plugin_turbo_ucache.conf`

| 键                          | 类型   | 默认/示例                        | 说明                               |
| --------------------------- | ------ | -------------------------------- | ---------------------------------- |
| `turbo.plugin.name`       | string | `ucache`                       | 插件名                             |
| `turbo.plugin.pkg`        | string | `libucache_os_turbo_plugin.so` | 共享库名称                         |
| `migrate.migrateInterval` | uint32 | `1000`ms                      | 迁移执行线程的等待周期，必须大于0 |

`migrate.migrateInterval=0`或读取失败会使UCache配置初始化失败。

## SMAP策略

SMAP从`/opt/ubturbo/conf/smap/smap_strategy.conf`读取扁平键值。该文件由ubturbo-smap RPM以`%config`方式安装（属主 `ubturbo:ubturbo`，权限 `0640`），RPM升级时新版配置直接覆盖旧配置；若旧配置曾被用户修改，升级会将其自动备份为`.rpmorig`，便于比对后合并到新版文件；文件自带注释，说明每键的取值范围。SMAP只读取该文件，运行期不会生成或回写；读取路径固定在SMAP策略配置模块内，不能通过调用方参数或环境变量覆盖。单独部署SMAP且未安装RPM时，需手动创建目录与文件，并为实际运行主体设置合适的最小权限。`#`开头的行是注释。

解析表包含24个键，全部可选，键缺席时沿用下表内置默认值，不存在必填项：

| 键                                        |          默认值 | 有效范围/格式                          |
| ----------------------------------------- | ---------------: | -------------------------------------- |
| `smap.scan.period`                      |              200 | 50-60000，单位ms                     |
| `smap.migrate.period`                   |             2000 | 500-300000，单位ms，且不小于扫描周期 |
| `smap.remote.freq.percentile`           |               99 | 1-100                                 |
| `smap.slow.threshold`                   |                2 | 0-6000（迁移周期上限/扫描周期下限）   |
| `smap.freq.wt`                          |                0 | 0–65535                               |
| `smap.remote.hot.threshold`             |            65535 | 0–65535                               |
| `smap.group.swap.ratio`                 |                1 | 0–10                                  |
| `smap.group.swap.min.remote.freq`       |                0 | 0–65535                               |
| `smap.group.swap.min.freq.gain`         |                0 | 0–65535                               |
| `smap.group.swap.local.watermark.ratio` |               95 | 0–100                                 |
| `smap.migrate.mode`                     |                0 | 0：LD/ST；1：URMA                      |
| `smap.zero.freq.migrate.enable`         |             true | `true` / `false`                   |
| `smap.adaptive.ratio.enable`            |             true | `true` / `false`                   |
| `smap.adaptive.period.enable`           |            false | `true` / `false`                   |
| `smap.adaptive.fast.scan.period`        |              200 | 50–60000，单位ms                     |
| `smap.adaptive.fast.migrate.period`     |             2000 | 500–300000，单位ms，且为扫描周期整数倍 |
| `smap.adaptive.slow.scan.period`        |             3000 | 50–60000，单位ms                     |
| `smap.adaptive.slow.migrate.period`     |             3000 | 500–300000，单位ms，且为扫描周期整数倍 |
| `smap.period.file.config.switch`        |            false | `true` / `false`                   |
| `smap.scan.cpu`                         |     空值=未配置 | `min-max`，如`0-63`，允许`35 - 63`   |
| `smap.ub.bw.threshold`                  |                0 | 0–65535                               |
| `smap.remote.scan.mode`                 |                1 | 0：纯软；1：软硬结合；2：纯硬         |
| `smap.swap.enable`                      |            false | `true` / `false`                      |
| `smap.l3.cold.threshold`                |               30 | 1–62，单位秒                          |

**关键配置说明**

- **`smap.swap.enable`**
  - 控制按进程内核换出开关。`false`（默认）时内核换出功能保持关闭，不下发任何换出配置；`true`时本开关与`smap.l3.cold.threshold`在一条命令中一并下发内核。
  - 2M大页（hugetlb）页面是否参与换出由运行内核的hugetlb swap能力决定（探测 `/proc/meminfo` 是否存在 `HugePages_Swap` 行）；不具备该能力时仅普通进程页面换出生效，配合4K虚机/普通进程场景使用。

- **`smap.l3.cold.threshold`**
  - 为L3冷周期时长（秒）：页面连续冷置超过该时长后进入内核换出待处理阶段。
  - 仅在`smap.swap.enable=true`时生效。

- **`smap.scan.cpu`**
  - 空值（如`smap.scan.cpu =`）表示未配置：不下发内核、迁移线程不绑核，内核默认全CPU生效。
  - 显式配置时绑定扫描workqueue与迁移线程到`[min, max]`，`min <= max`且两者均不得超出系统possible CPU范围（参见 `/sys/devices/system/cpu/possible`）。

- **单键与文件处理规则**
  - 单键非法（越界、非法字符、解析失败）仅告警并废弃该键（该键保持当前/默认值），错误日志带行号，其余键照常生效。
  - 未知键、重复键仅告警不阻断（重复键保留首个值）。
  - value仅允许字母、数字、`.`、`_`、`-` 和空格，长度不超过64。
  - 跨字段校验失败（如扫描周期大于迁移周期）时本轮配置整体不应用，内存保持上一次有效配置；文件缺失或读取失败同样保持当前值。
  - 配置文件归用户/RPM所有；RPM升级直接以新版配置覆盖旧版（旧版曾修改的内容备份为 `.rpmorig`），升级后以新文件内容为准。

- **`smap.adaptive.period.enable=true` 时的周期自动调节**
  - SMAP按单个进程热页在本地/远端的放置比例自动调节其扫描与迁移周期：比例变化剧烈（surge）时切到快档（fast），比例稳定或进程空闲（idle）时切到慢档（slow）。
  - 该开关独立于 `smap.period.file.config.switch` 被读取；关闭时进程沿用固定的 `smap.scan.period` / `smap.migrate.period`。

- **快、慢两档周期的取值规则**
  - 默认（四键缺席或 `smap.period.file.config.switch=false`）生效代码内置默认值：快档200/2000 ms、慢档3000/3000 ms。
  - 仅当 `smap.period.file.config.switch=true` 且 `adaptive.fast.*` / `adaptive.slow.*` 四键写入时，才以文件值（RPM默认内容为快档300/3000 ms、慢档5000/5000 ms）覆盖内置默认值；四键缺席时，每次重读均回退内置默认值。

- **快、慢两档的约束条件**
  - 扫描周期在50–60000 ms。
  - 迁移周期在500–300000 ms。
  - 迁移周期为扫描周期的整数倍（`migrate % scan == 0`）。
  - 否则本轮配置整体不应用。

- **`smap.period.file.config.switch=true`**
  - 才允许周期读取的文件值覆盖内存中的策略配置。
  - 生产环境修改周期、CPU范围或迁移方式前，应先评估扫描开销、迁移流量和业务抖动。

- **`smap.remote.scan.mode`**
  - 控制远端节点扫描模式，硬件判热仅鲲鹏950机型支持，硬件不可用时自动降级为纯软扫描。
  - 修改后下个迁移周期生效，无需重插内核模块。
  - 配置项缺失或本轮校验失败时沿用上一次有效配置（尚未配置时使用默认值）。

## 配置变更流程

1. 备份单个待修改文件，而不是整个安装目录。
2. 校验键名、类型、范围、插件库和模块码。
3. 在维护窗口重启UBTurbo，或按SMAP文件开关规则等待周期生效。
4. 检查日志中是否存在解析回退或模块启动失败。
5. 验证IPC和迁移行为；异常时恢复备份并重启。

配置文件不得包含密码、令牌、私钥或不必要的PID、内存地址等敏感运行数据。
