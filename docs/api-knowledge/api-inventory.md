# appspawn API清单

本模块全部对外API面的盘点。appspawn 为应用进程孵化服务：共3类API面（A1/A7/A8）、8个API组——客户端socket协议与消息构建（核心）、HNP原生包管理、DEC配置查询、模块引擎hook扩展、两个CLI、配置声明格式。跨进程契约是本地socket上的TLV协议（无IDL/SA面，无C API/NAPI面）。

> 源码基线：`29e2770c1dc80f67835dde12b4aced065f71e7f0`（基线日期：2026-11-23）。
> 每组的契约详情见 [API实体知识](appspawn-Api.md)；本页只回答"有什么、给谁用、多稳定"。

## API分类总览

| API类别 | 覆盖内容（目录/头文件） | 主要消费者 | 稳定性 | 详细条目 |
|---|---|---|---|---|
| Inner API（C/C++，A1） | `interfaces/innerkits`（client/hnp/dec_util/permission/include 五个子域）+ `modules/module_engine/include/appspawn_hook.h` | 框架子系统（AbilityRuntime/包管理）、扩展模块开发者 | 导出面以 versionscript/stub 清单为界（协议跨版本冻结） | 见"各API面明细"第1节 |
| CLI / 工具（A7） | `service/hnp`（hnp、hnpcli）、`service/devicedebug` | 开发者/调试 | 命令语义稳定 | 见"各API面明细"第2节 |
| 配置声明格式（A8） | `appspawn.cfg` 等服务cfg、`appdata-sandbox*.json`、预加载清单JSON | 配置编写者/沙箱策略维护方 | 沙箱JSON属安全边界 | 见"各API面明细"第3节 |

说明：appspawn 无 A2 SA IPC面（无IDL、无sa_profile——跨进程契约是socket TLV协议，归入孵化客户端组）；无 A3 HDI、A4 C API、A5 NAPI、A6 DDK 面，已裁剪。

## 各API面明细

### 1. Inner API（C/C++）

| 头文件 | 库（BUILD.gn目标） | 接口组/类 | 用途一句话 | 条目 |
|---|---|---|---|---|
| `interfaces/innerkits/include/appspawn.h` | appspawn_client（导出面以 `interfaces/innerkits/client/libappspawn_client.versionscript` 为界） | AppSpawnClient / AppSpawnReqMsg API族 | 孵化请求的客户端接入与TLV消息构建 | 孵化客户端与消息协议（appspawn_client） |
| `interfaces/innerkits/hnp/include/hnp_api.h` | hnpapi | NativeInstallHnp / NativeUnInstallHnp | HNP原生包的安装与卸载 | HNP 原生包管理（hnpapi） |
| `interfaces/innerkits/dec_util/include/dec_api.h` | appspawn_dec_util | GetDecPathMap / GetIgnoreCaseDirs | DEC路径与忽略大小写目录配置查询 | DEC 配置查询（appspawn_dec_util） |
| `interfaces/innerkits/include/dec_config.h` | 无独立库（头文件内联，随消费方编译） | GetDecIgnoreCaseList + DEC_MODE_* | DEC忽略大小写目录静态配置（header-only） | DEC 配置查询（appspawn_dec_util） |
| `interfaces/innerkits/permission/appspawn_mount_permission.h` | 编入 appspawn_client（无独立目标） | SandboxPermissionNode 等结构 | 客户端/服务端共享的权限挂载节点结构 | 沙箱权限挂载结构（appspawn_mount_permission.h） |
| `modules/module_engine/include/appspawn_hook.h` | libappspawn_module_engine（native stub：导出以 `modules/module_engine/stub/libappspawn.stub.json` 为界，26符号，核实日期 2026-12-09） | AddAppSpawnHook / AddServerStageHook / AddProcessMgrHook 族 | 扩展模块接入孵化各阶段 | 模块引擎 Hook API（libappspawn_module_engine） |

bundle.json build.inner_kits 声明三个库：appspawn_client（头 `interfaces/innerkits/include/appspawn.h`）、hnpapi（头 `interfaces/innerkits/hnp/include/hnp_api.h`）、appspawn_dec_util（头 `interfaces/innerkits/dec_util/include/dec_api.h`）。

### 2. CLI / 工具

| 工具 | 入口 | 子命令/用法 | 说明 | 条目 |
|---|---|---|---|---|
| hnp | `service/hnp/hnp_main.c` | install（-u/-p/-i/-s/-a/-f/-I/-S）、uninstall（-u/-p） | 设备上安装/卸载HNP原生包 | hnp / hnpcli CLI |
| hnpcli | `service/hnp/hnpcli_main.c` | pack（-i/-o/-n/-v） | 打包原生软件为.hnp文件 | hnp / hnpcli CLI |
| devicedebug | `service/devicedebug/devicedebug_main.c` | help、kill（信号1-64） | 调试命令通道（进程信号） | devicedebug CLI |

### 3. 配置声明格式

| 格式 | 典型文件位置 | 声明对象 | 解析方 | 条目 |
|---|---|---|---|---|
| 服务cfg（init格式：jobs/services/socket字段） | `appspawn.cfg`、`nwebspawn.cfg`、`nativespawn.cfg`、`cjappspawn.cfg`、`hybridspawn.cfg`、`appspawndf.cfg` | 孵化服务进程定义（socket 0660 root:appspawn、critical [1,4,240]、secon、bootevents） | init（跨仓本格式） | 启动与沙箱配置声明格式（cfg / sandbox JSON / preload清单） |
| 沙箱JSON（common/app-base/mount-paths/sandbox-ns-flags等节） | `appdata-sandbox.json`、`appdata-sandbox64.json`、`appdata-sandbox-asan.json`、`appdata-sandbox-isolated.json` | 每应用沙箱挂载拓扑（安装至 /etc/sandbox） | appspawn沙箱模块（本仓） | 启动与沙箱配置声明格式（cfg / sandbox JSON / preload清单） |
| 预加载清单JSON | `appspawn_preload.json`、`appspawn_preload_ets.json`、`appspawn_systemLib.json` | 预加载so/系统库清单 | appspawn（本仓） | 启动与沙箱配置声明格式（cfg / sandbox JSON / preload清单） |
| init.rc格式（兼容） | `appspawn.rc` | appspawn服务启动项 | 平台init（兼容格式） | 启动与沙箱配置声明格式（cfg / sandbox JSON / preload清单） |

## 消费者视图

| API面 | 已知主要消费方 | 跨仓同步点（如有） |
|---|---|---|
| appspawn_client（孵化协议） | AbilityRuntime（AbilityManagerService孵化应用）、nwebspawn/nativespawn/cjappspawn/hybridspawn各前端客户端 | TLV协议与AppSpawnMsgType跨进程跨版本冻结（服务端由本仓5个二进制承载）；`APP_FLAGS_WAIT_FOR_HIPERF`（53）需AbilityManagerService在镜像模板StartProcess时置位，并与`APP_FLAGS_DEBUGGABLE`联合判定 |
| hnpapi | 包管理服务（bundle framework安装链）、hnp工具 | HNP包格式（hnp.json，打包方为hnpcli） |
| appspawn_dec_util | sandbox_manager_service（包管理侧，清理DEC路径） | decPath列表与沙箱JSON内容对应 |
| 模块引擎hook API | `modules` 下全部动态模块（ace_adapter、asan、nweb_adapter、sandbox、common、spm等）及产品自定义模块 | `modules/module_engine/stub/libappspawn.stub.json` 符号清单与 STAGE_* 枚举值（模块ABI） |
| 沙箱JSON | appspawn沙箱模块、产品定制方 | 安装至 /etc/sandbox；与bundle框架的沙箱字段约定 |
| appspawn.cfg | init（启动编排） | socket名/属主与客户端 `interfaces/innerkits/client/appspawn_client.h` 的服务名约定 |

## 稳定性与变更边界

- **协议冻结（跨进程跨版本）**：孵化TLV协议（消息类型、TLV结构、AppFlagsIndex、AppDacInfo等报文结构）是appspawn与AbilityManagerService之间的线上契约，变更需两侧兼容性评审；msgType枚举只追加。
- **导出清单管控**：appspawn_client 导出符号以 `interfaces/innerkits/client/libappspawn_client.versionscript` 为界；模块引擎以 `modules/module_engine/stub/libappspawn.stub.json` 为界（AGENTS明确stub是模块可调符号的唯一真值）。
- **ABI冻结**：STAGE_* / HOOK_PRIO_* 常量值是模块ABI（AGENTS红线：禁止重排改名复用）。
- **安全边界**：appdata-sandbox*.json、UID/GID/caps/APL/DEC enforcement（modules/spm）变更属安全评审项。
- **自由演进**：hnp/hnpcli/devicedebug命令实现、dec_config.h静态列表（随沙箱策略演进需产品同步）。
