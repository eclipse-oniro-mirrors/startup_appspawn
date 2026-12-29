# appspawn API实体知识

按API组组织，每组一张五维表：**接口定义、语义与场景、规格与约束、知识关联、代码与符号**。路径相对仓根；孵化管线/沙箱/hook机制细节见 [../knowledge/appspawn-Technology.md](../knowledge/appspawn-Technology.md) 与 [../knowledge/appspawn-Entity.md](../knowledge/appspawn-Entity.md)，本页聚焦"对外契约"。

> 源码基线：`29e2770c1dc80f67835dde12b4aced065f71e7f0`（基线日期：2026-11-23）。
> API分组与总览见 [api-inventory.md](api-inventory.md)；只摘录本模块**对外承诺**的方法，内部辅助函数不入本页。客户端导出符号边界以 `interfaces/innerkits/client/libappspawn_client.versionscript` 为准，模块引擎以 `modules/module_engine/stub/libappspawn.stub.json` 为准。

## 孵化客户端与消息协议（appspawn_client）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/innerkits/include/appspawn.h`（对外API声明）、`interfaces/innerkits/client/appspawn_client.h`（内部类型与超时常量；appspawn_client库，`interfaces/innerkits/client/BUILD.gn`） |
| 关键方法 | 客户端生命周期：`AppSpawnClientInit(serviceName, handle)`（服务名取 APPSPAWN_SERVER_NAME / NWEBSPAWN_SERVER_NAME / CJAPPSPAWN_SERVER_NAME / NATIVESPAWN_SERVER_NAME / HYBRIDSPAWN_SERVER_NAME / APPSPAWNDF_SERVER_NAME）、`AppSpawnClientDestroy(handle)`；请求发送：`AppSpawnClientSendMsg(handle, reqHandle, result)`、`AppSpawnClientSendUserLockStatus(userId, isLocked, timeoutSec)`；消息构建：`AppSpawnReqMsgCreate(msgType, processName, reqHandle)`、`AppSpawnTerminateMsgCreate(pid, reqHandle)`、`AppSpawnReqMsgFree(reqHandle)`、`AppSpawnReqMsgSetBundleInfo`、`AppSpawnReqMsgSetAppFlag`、`AppSpawnReqMsgSetAppDacInfo`、`AppSpawnReqMsgSetAppDomainInfo`、`AppSpawnReqMsgSetAppInternetPermissionInfo`、`AppSpawnReqMsgSetAppAccessToken`、`AppSpawnReqMsgSetAppOwnerId`、`AppSpawnReqMsgAddPermission`、`AppSpawnClientAddPermission`、`AppSpawnReqMsgAddExtInfo`、`AppSpawnReqMsgAddStringInfo`、`AppSpawnReqMsgAddFd(fdName, fd)`、`AppSpawnReqMsgSetCheckpointInfo`；权限索引：`GetPermissionIndex`、`GetMaxPermissionIndex`、`GetPermissionByIndex`；退出监听：`SpawnListenFdSet`/`SpawnListenCloseSet`、`NativeSpawnListenFdSet`/`NativeSpawnListenCloseSet`、`HybridSpawnListenFdSet`/`HybridSpawnListenCloseSet` |
| 数据类型 | 消息类型 AppSpawnMsgType（MSG_APP_SPAWN、MSG_GET_RENDER_TERMINATION_STATUS、MSG_SPAWN_NATIVE_PROCESS、MSG_DUMP、MSG_BEGET_CMD、MSG_BEGET_SPAWNTIME、MSG_UPDATE_MOUNT_POINTS、MSG_RESTART_SPAWNER、MSG_DEVICE_DEBUG、MSG_UNINSTALL_DEBUG_HAP、MSG_LOCK_STATUS、MSG_OBSERVE_PROCESS_SIGNAL_STATUS、MSG_LOAD/UNLOAD_WEBLIB_IN_APPSPAWN、MSG_SPAWN_IMAGE_PROCESS、MSG_SPAWN_WORKER_PROCESS）；应用标志 AppFlagsIndex（0~MAX_FLAGS_INDEX 63；追加 APP_FLAGS_WAIT_FOR_HIPERF=53，用于标识等待 hiperf 放行的调试镜像模板）；AppDacInfo{uid, gid, gidCount, gidTable[64], userName}；结果 AppSpawnResult{result, pid, checkPointId}；扩展字段名宏 MSG_EXT_NAME_*（render-cmd、HspList、Overlay、DataGroup、AppEnv、AppExtension、AppPid、ptyName、AccountId、ProvisionType、ProcessType、MaxChildProcess、AppFd、Permissions、uid、ExtensionType、APITargetVersion、ParentUid、AppSignType、AppDistributionType、XpmIdType、IPCGroup、AgentId） |
| 获取方式 | AppSpawnClientInit取客户端句柄（线程安全，全局一个）；句柄上构建消息→发送 |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | SendMsg为**同步请求-应答**：阻塞至孵化服务返回结果（受理+pid），应答填充AppSpawnResult；消息构建系列为TLV编码（类型-长度-值），SendMsg成功后消息句柄由库释放，未发送须自行Free |
| 典型调用流程 | ClientInit→ReqMsgCreate→逐项Set/Add（bundle、dac、domain、token、权限、扩展）→SendMsg→解析result.pid→ClientDestroy |
| 前置条件 | 服务端进程已由init拉起（socket已创建，见 `appspawn.cfg` 服务声明）；字符串入参必须合法（null、空串、超长返回错误）；进程名≤255、bundle名≤255、apl≤31、ownerId≤63 |
| 后置状态 | 成功后子进程已fork并进入孵化管线（exec结果异步，进程退出经SpawnListenFd管道上报）；失败无副作用 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | socket 0660属主root:appspawn（`appspawn.cfg` 声明）；客户端需在appspawn组；uid/gid、caps、APL/DEC由服务端SPM链执行（客户端仅提供申报值） |
| 错误码 | 客户端错误经 `util/include/appspawn_error.h` 位段宏体系（DECLARE_APPSPAWN_ERRORCODE(module, submodule, error)，如 APPSPAWN_ERROR_MSG_TO_LONG、APPSPAWN_ERROR_MSG_INVALID）；HNP子域0x2000基（见HNP组） |
| 线程与并发 | Client句柄线程安全（内部mutex）；单条消息的构建系列**不支持多线程并发**（appspawn.h注释明示）；重试常量 MAX_RETRY_SEND_COUNT 2、RETRY_TIME 200ms |
| 容量与配额 | TLV name≤32（APPSPAWN_TLV_NAME_LEN）；消息总长≤64KB（MAX_MSG_TOTAL_LENGTH）；扩展值≤32KB（EXTRAINFO_TOTAL_LENGTH_MAX）；TLV条数≤128（MAX_TLV_COUNT）；fd≤16（APP_MAX_FD_COUNT）、fd名≤20（APP_FDNAME_MAXLEN）；gid≤64（APP_MAX_GIDS）；默认超时 TIMEOUT_DEF 2s（ASAN 10s、CJ客户端10s）；客户端可设超时区间 2~120s（APPSPAWN_CLIENT_TIMEOUT_MIN/MAX，`interfaces/innerkits/client/appspawn_client.h`） |
| 稳定性等级 | 协议跨版本冻结：TLV结构、msgType枚举、AppFlagsIndex、AppDacInfo为线上ABI；导出符号以 `interfaces/innerkits/client/libappspawn_client.versionscript` 为界（当前31符号） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | init pre-fork socket（`appspawn.cfg`）；TLV协议与消息实体见 [../knowledge/appspawn-Entity.md](../knowledge/appspawn-Entity.md) 孵化消息一节、[../knowledge/appspawn-Technology.md](../knowledge/appspawn-Technology.md) TLV协议一节 |
| 下游影响 | 服务端5个二进制（appspawn/nwebspawn/nativespawn/cjappspawn/hybridspawn，`standard/BUILD.gn` 编译期define区分）分发处理；孵化全程hook链见模块引擎组 |
| 平级关联 | AppSpawnClientSetTimeout存在于实现（`interfaces/innerkits/client/appspawn_client.c`）但未列入versionscript导出——非对外承诺面，调用方不应依赖 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/innerkits/include/appspawn.h` |
| 实现入口 | `interfaces/innerkits/client/appspawn_client.c`（连接与收发）、`interfaces/innerkits/client/appspawn_msg.c`（消息构建）、`modules/sandbox/appspawn_permission.c`（权限索引，编入appspawn_client） |
| IPC接口码/协议 | TLV编码：`modules/module_engine/include/appspawn_msg.h`（APPSPAWN_MSG_MAGIC 0xEF201234、4字节对齐APPSPAWN_ALIGN、socket名 AppSpawn/NWebSpawn/CJAppSpawn/NativeSpawn/HybridSpawn/AppSpawndf） |
| 测试参考 | `test/unittest/app_spawn_client_test/app_spawn_client_test.cpp`、`test/unittest/app_spawn_client_test/app_spawn_interface_test.cpp`；fuzz：`test/fuzztest/appspawnclientsendmsg_fuzzer` 等31个客户端fuzz用例 |

## HNP 原生包管理（hnpapi）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/innerkits/hnp/include/hnp_api.h`（hnpapi库，`interfaces/innerkits/hnp/BUILD.gn`） |
| 关键方法 | `NativeInstallHnp(userId, hnpRootPath, hapInfo, installOptions, sessionId)` 安装HNP原生包；`NativeUnInstallHnp(userId, packageName)` 卸载 |
| 数据类型 | HapInfo{packageName[256], hapPath[512], abi[128], appIdentifier[64], independentSignHnpPaths, isSideloadApp}；安装选项 OPTION_INDEX_FORCE 0（强制安装，忽略旧版本）；错误码宏 HNP_API_ERRNO_* |
| 获取方式 | 直接函数调用 |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 安装走独立子进程（内部fork执行实际安装），返回值为**安装结果码**（同步完成语义）；开发者模式下才允许 |
| 典型调用流程 | 包管理安装HAP时→提取HapInfo→NativeInstallHnp→hnp包落盘到用户hnp目录→设备上可执行 |
| 前置条件 | 设备处于开发者模式（否则 HNP_API_NOT_IN_DEVELOPER_MODE）；hap路径与abi有效；HNP功能产品使能 |
| 后置状态 | 安装成功写入hnp根目录结构；卸载移除对应包目录 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 供系统服务（包管理）调用；HNP安装能力产品可裁剪（HNP_API_ERRNO_HNP_INSTALL_DISABLED） |
| 错误码 | `interfaces/innerkits/hnp/include/hnp_api.h`：基址 HNP_API_ERRNO_BASE 0x2000；0x2001参数非法、0x2002 fork失败、0x2003等待子进程失败、0x2004非开发者模式、0x2005管道创建失败、0x2006读管道失败、0x2007取返回码失败、0x2008内存移动失败、0x2009产品不支持HNP安装、0x2010参数超上限 |
| 线程与并发 | 内部fork+waitpid，调用方线程阻塞至安装完成 |
| 容量与配额 | 包名256、hap路径512、abi 128、appIdentifier 64（PACK_NAME_LENTH/HAP_PATH_LENTH/ABI_LENTH/APP_IDENTIFIER_LEN） |
| 稳定性等级 | 自由演进（随HNP生态演进；错误码与签名兼容需注意） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | hnp包格式（hnp.json，打包工具hnpcli）；HNP概念见 [../knowledge/glossary.md](../knowledge/glossary.md) |
| 下游影响 | hnp安装链：`service/hnp`（hnp/hnpcli工具与安装服务） |
| 平级关联 | hnp CLI是同能力的命令行形态；bundle framework安装HAP时经本API级联安装hnp |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/innerkits/hnp/include/hnp_api.h` |
| 实现入口 | `interfaces/innerkits/hnp/src/hnp_api.c` |
| IPC接口码/协议 | 无独立协议（内部fork子进程+管道取回码，环境变量 HNP_INFO_RET_FD_ENV 传递fd） |
| 测试参考 | `test/moduletest/hnp_sample`、`test/unittest/app_spawn_client_test/app_spawn_interface_test.cpp`（hnp链路相关用例） |

## DEC 配置查询（appspawn_dec_util）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/innerkits/dec_util/include/dec_api.h`（appspawn_dec_util库，`interfaces/innerkits/dec_util/BUILD.gn`）；静态常量头 `interfaces/innerkits/include/dec_config.h`（header-only） |
| 关键方法 | `GetDecPathMap(void)` 从沙箱JSON取权限→decPath映射；`GetIgnoreCaseDirs(void)` 取忽略大小写目录列表；`GetDecIgnoreCaseList(noShareFsEnabled, count)`（`interfaces/innerkits/include/dec_config.h` 内联）按NoShareFs状态选列表 |
| 数据类型 | 返回std::map<std::string, std::vector<std::string>>与std::vector<std::pair<std::string, int>>；模式常量 DEC_MODE_IGNORE_CASE 0、DEC_MODE_NOT_IGNORE_CASE 1 |
| 获取方式 | 直接函数调用（C++） |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 只读查询沙箱JSON中的DEC（Dynamic Enhance Control，tokenid+路径策略，非fscrypt）配置；头文件注释限定调用方为sandbox_manager_service，用于应用包变更时清理decPath |
| 典型调用流程 | 应用包变更→sandbox_manager_service调GetDecPathMap→按权限前缀清理对应dec路径 |
| 前置条件 | 沙箱JSON已安装（/etc/sandbox）；进程可读该配置 |
| 后置状态 | 无（纯查询） |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 配置读取按进程权限（沙箱JSON安装于系统目录） |
| 错误码 | 异常经容器/空返回表达（无独立错误码头） |
| 线程与并发 | 查询无锁（每次重读文件），高频调用方应缓存 |
| 容量与配额 | 随沙箱JSON规模 |
| 稳定性等级 | 自由演进（接口限定单一消费方，变更随包管理同步） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | `appdata-sandbox.json` 的decPath配置节；DEC概念见 [../knowledge/glossary.md](../knowledge/glossary.md) |
| 下游影响 | 决定包变更时清理哪些动态增强路径 |
| 平级关联 | dec_config.h静态忽略大小写列表由本仓沙箱模块消费（`modules/sandbox/sandbox_dec.c`） |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/innerkits/dec_util/include/dec_api.h` |
| 实现入口 | `interfaces/innerkits/dec_util/src/dec_api.cpp` |
| IPC接口码/协议 | 无 |
| 测试参考 | `test/unittest/dec_api_test/dec_api_test.cpp`、`test/unittest/dec_util_test` |

## 沙箱权限挂载结构（appspawn_mount_permission.h）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/innerkits/permission/appspawn_mount_permission.h`（无独立库目标；源文件 `interfaces/innerkits/permission/appspawn_mount_permission.c` 编入 appspawn_client，服务侧由 `modules/sandbox`、`modules/spm` 消费同名头） |
| 关键方法 | 无导出函数——共享数据结构与宏：SandboxPermissionNode（权限节点：permissionIndex、opcode、name柔性数组）、SandboxQueue、SandboxMountNode；宏 `PERMISSION_NAME(node)`（APPSPAWN_CLIENT编译开关决定取name或section.name）；OPCODE_INVALID -1 |
| 数据类型 | opcode来自access_token模块的权限操作码；permissionIndex与孵化消息权限索引对应 |
| 获取方式 | 结构体内嵌使用（客户端构建、服务端消费） |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 客户端把权限名解析成索引（GetPermissionIndex族），消息携带索引；服务端按索引挂载对应沙箱路径（权限→路径映射在沙箱模块） |
| 典型调用流程 | AppSpawnClientAddPermission→查索引→TLV编码→服务端展开为挂载点 |
| 前置条件 | 权限名在access_token注册的权限表内 |
| 后置状态 | 沙箱挂载行为在服务端执行 |
 
### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | opcode/权限映射是安全敏感面（见AGENTS约束：SPM/caps变更需owner评审） |
| 错误码 | OPCODE_INVALID -1表示未找到opcode |
| 线程与并发 | 随宿主（客户端构建线程） |
| 容量与配额 | 权限数量受access_token侧上限（GetMaxPermissionIndex运行时查询） |
| 稳定性等级 | 自由演进（结构跨进程使用的部分随消息协议演进，需两侧同步） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | access_token模块权限表（跨仓） |
| 下游影响 | 沙箱挂载与SPM授权链（[../knowledge/appspawn-Technology.md](../knowledge/appspawn-Technology.md) 沙箱挂载一节） |
| 平级关联 | 与孵化消息权限TLV配合使用 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/innerkits/permission/appspawn_mount_permission.h` |
| 实现入口 | `interfaces/innerkits/permission/appspawn_mount_permission.c`、`modules/sandbox/appspawn_permission.c`（索引查询实现） |
| IPC接口码/协议 | 随孵化消息TLV传递 |
| 测试参考 | `test/unittest/app_spawn_client_test/app_spawn_interface_test.cpp` |

## 模块引擎 Hook API（libappspawn_module_engine）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `modules/module_engine/include/appspawn_hook.h`（libappspawn_module_engine，native stub库；**模块可调符号以 `modules/module_engine/stub/libappspawn.stub.json` 为唯一真值，当前26符号（基线时18，subspawn 特性合入后演进，核实日期 2026-12-09）**） |
| 关键方法 | 阶段注册：`AddServerStageHook(stage, prio, hook)`（服务阶段）、`AddAppSpawnHook(stage, prio, hook)`（孵化管线阶段）、`AddProcessMgrHook(stage, prio, hook)`（进程变化）、内联 `AddPreloadHook(prio, hook)`；其余引擎符号（stub清单内）：`RegChildLooper`、`MakeDirRec`、`GetAppSpawnMsgInfo`、`GetAppSpawnMsgExtInfo`、`CheckAppSpawnMsgFlag`、`CheckAppSpawnMsgFlagsSet`、`SetAppSpawnMsgFlag`、`GetSpawnedProcess`、`DumpAppSpawnMsg`、`AppSpawnDump`、`AppSpawnEnvClear`、`AppSpawnHookExecute`、`GetAppSpawnMgr`；subspawn 扩展（2026-12-09 核实新增）：策略解析 `ResolvePolicy`（`modules/module_engine/include/spawn_policy.h`）、消息校验与进程记录族 `CheckAppSpawnMsg`/`GetAppSpawnMsgFromBuffer`/`DecodeAppSpawnMsg`/`DeleteAppSpawnMsg`/`AddSpawnedProcess`（声明见 `standard/appspawn_manager.h`）、`ProcessMgrHookExecute`（声明见 `modules/module_engine/include/appspawn_hook.h`）、subspawn 启停 `GetSubspawnStartInfo`/`SubspawnSetStartResult`（声明见 `standard/subspawn_manager.h`）、`ReapSubspawnProcess`（声明见 `standard/appspawn_service.h`）；注：沙箱变量扩展与扩展属性注册符号（`AddVariableReplaceHandler`/`RegisterExpandSandboxCfgHandler`）已随 modern sandbox 重构自 stub 与头文件移除 |
| 数据类型 | 阶段枚举 AppSpawnHookStage：STAGE_SERVER_PRELOAD 10、STAGE_SERVER_LOCK、STAGE_SERVER_ARKWEB_PRELOAD/UNLOAD、STAGE_SERVER_EXIT、STAGE_SERVER_APP_ADD/CLEANUP/DIED、STAGE_PARENT_PRE_FORK 20~STAGE_PARENT_BOOT_IMG（含POST_FORK/PRE_RELY/POST_RELY/MSG_DECODE/UNINSTALL/SPAWN_ABORT）、STAGE_CHILD_PRE_COLDBOOT 30~STAGE_CHILD_PRE_RUN（含EXECUTE/PRE_RELY/POST_RELY）、STAGE_CREATE_SUBSPAWN_PRE_FORK/STAGE_CREATE_SUBSPAWN_EXECUTE（subspawn，2026-12-09 核实新增）；优先级 HOOK_PRIO_HIGHEST 1000 / COMMON 2000 / DFX_PRELOAD 2500 / SANDBOX 3000 / SANDBOX_MARK_PATH 3500 / PROPERTY 4000 / LOWEST 5000；回调签名 ServerStageHook、AppSpawnHook、ProcessChangeHook；模块自注册宏 `MODULE_CONSTRUCTOR`、`MODULE_DESTRUCTOR` |
| 获取方式 | 模块so内直接调用（构造期注册） |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 模块经构造函数向引擎注册阶段钩子；孵化每个请求按阶段以优先级序执行hook；hook返回0成功，非0按阶段语义处理（spawn abort等） |
| 典型调用流程 | 编写模块so→MODULE_CONSTRUCTOR内AddAppSpawnHook(STAGE_CHILD_EXECUTE, HOOK_PRIO_COMMON, hook)→so安装至 lib*/appspawn/<类型> 目录→appspawn加载→每次孵化执行 |
| 前置条件 | 符号在stub清单内（编译期校验）；模块随appspawn加载（非按需） |
| 后置状态 | 注册的hook在进程生命周期内常驻 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 模块so部署受系统镜像权限管控；模块运行在appspawn进程权限内（高敏：sandbox/spm模块即经此机制） |
| 错误码 | 注册失败返回非0；hook执行错误传播给引擎 |
| 线程与并发 | appspawn服务单线程事件循环（hook内禁阻塞，见 [../knowledge/coding-standards.md](../knowledge/coding-standards.md)）；child阶段hook运行在被fork的子进程 |
| 容量与配额 | 无显式数量上限（按优先级排序执行） |
| 稳定性等级 | **ABI冻结**：STAGE_*与HOOK_PRIO_*值是模块兼容性承诺（AGENTS红线：禁重排/改名/复用）；导出面以stub JSON为界，新增引擎API必须同步改 `modules/module_engine/stub/libappspawn.stub.json` |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | hookmgr容器（来自init仓libbegetutil，跨仓依赖 init:libbegetutil）；机制见 [../knowledge/appspawn-Technology.md](../knowledge/appspawn-Technology.md) hook引擎一节 |
| 下游影响 | `modules` 全部动态模块（ace_adapter、asan、nweb_adapter、sandbox、common、spm、hnp等） |
| 平级关联 | 与init仓的libinit_module_engine同构设计（BOOTSTAGE vs STAGE_*，二者独立不可混用） |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `modules/module_engine/include/appspawn_hook.h` |
| 实现入口 | `modules/module_engine`（引擎实现）；消息访问辅助 `modules/module_engine/include/appspawn_msg.h` |
| IPC接口码/协议 | 无（进程内符号绑定，stub校验） |
| 测试参考 | `test/unittest/app_spawn_standard_test`（模块链路用例）、`test/moduletest/plugin-sample`（模块样例） |

## hnp / hnpcli CLI

### 接口定义

| 子维度 | 内容 |
|---|---|
| 工具入口 | hnp：`service/hnp/hnp_main.c`（设备端包管理CLI）；hnpcli：`service/hnp/hnpcli_main.c`（开发机打包CLI） |
| 子命令表 | hnp install：-u用户id（必填）、-p包名（必填）、-i安装路径（必填）、-s源路径（必填）、-a系统abi（必填）、-f强制安装（忽略旧版本）、-I独立签名appIdentifier、-S独立签名包路径；hnp uninstall：-u用户id、-p包名；hnpcli pack：-i源目录、-o输出路径（缺省当前目录）、-n软件名（目录无hnp.json时必填）、-v版本（同上） |
| 用法示例 | hnp install -u 1000 -p app_sample -i /data/app_sample/ -s /data/app_hap/demo.hap -a arm64 -f；hnpcli pack -i /usr1/native_sample -o /usr1/output -n native_sample -v 1.1 |
| 获取方式 | /system/bin/hnp、hnpcli（shell执行） |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | hnp在设备上安装/卸载HNP原生包（经NativeManagerCmd分发）；hnpcli把原生软件目录打包为.hnp文件（含hnp.json清单） |
| 典型调用流程 | 开发机hnpcli pack→推送.hnp/源目录→设备hnp install（开发者模式） |
| 前置条件 | hnp install需开发者模式；参数齐备（缺参打印usage） |
| 后置状态 | 与NativeInstallHnp/NativeUnInstallHnp同效果 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | shell/hnp组权限；开发者模式校验 |
| 错误码 | HNP_ERRNO_*（命令行输出+非零退出） |
| 线程与并发 | 单进程单次执行 |
| 容量与配额 | 同HNP API（路径长度等） |
| 稳定性等级 | 命令名与参数语义稳定（开发者依赖） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | hnpapi库（安装能力复用） |
| 下游影响 | hnp包安装/打包产物 |
| 平级关联 | bundle framework安装链（应用装HAP时自动安装hnp）；hnp_wiki见 [../hnp_wiki.md](../hnp_wiki.md) |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `service/hnp/hnp_main.c`（usage与命令表）、`service/hnp/hnpcli_main.c` |
| 实现入口 | `service/hnp/installer`、`service/hnp/pack`（子命令实现目录） |
| IPC接口码/协议 | 经hnpapi（fork子进程+管道） |
| 测试参考 | `test/moduletest/hnp_sample`（hnp安装样例与链路用例） |

## devicedebug CLI

### 接口定义

| 子维度 | 内容 |
|---|---|
| 工具入口 | `service/devicedebug/devicedebug_main.c` |
| 子命令表 | help / -h（命令列表）；kill：向进程发信号（1-64），实现在 `service/devicedebug/kill/src` |
| 用法示例 | devicedebug kill <pid> <signal>（具体参数见help输出） |
| 获取方式 | /system/bin/devicedebug |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 设备调试命令通道的CLI入口（与孵化服务MSG_DEVICE_DEBUG消息族配合） |
| 典型调用流程 | shell输入devicedebug kill→命令校验→执行 |
| 前置条件 | shell权限 |
| 后置状态 | 目标进程收到信号 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 信号目标受进程权限约束 |
| 错误码 | 无效命令打印usage返回非零 |
| 线程与并发 | 单进程单次执行 |
| 容量与配额 | 信号范围1-64 |
| 稳定性等级 | 命令面稳定；新命令按命令表追加 |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | 孵化服务devicedebug消息链（MSG_DEVICE_DEBUG） |
| 下游影响 | 进程信号/调试操作 |
| 平级关联 | hnp CLI同为设备端工具 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `service/devicedebug/devicedebug_main.c`（命令表） |
| 实现入口 | `service/devicedebug/kill/src` |
| IPC接口码/协议 | 无（本地syscall） |
| 测试参考 | `test/unittest/devicedebug_test` |

## 启动与沙箱配置声明格式（cfg / sandbox JSON / preload清单）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 契约位置与解析方 | 服务cfg（init格式）：`appspawn.cfg` 等6个（jobs创建目录/cgroup、services声明：path含-mode与启动参数、importance -20、critical [1,4,240]、socket AppSpawn 0660 root:appspawn、sandbox:0、start-mode boot、secon、bootevents）——init解析（格式契约跨仓）；沙箱JSON：`appdata-sandbox.json`、`appdata-sandbox64.json`、`appdata-sandbox.json` 变体（asan/isolated）——本仓沙箱模块解析（create-only-on-demand、common、app-base、mount-paths、sandbox-ns-flags、src-path-info uid/gid/mode等节），安装至 /etc/sandbox；预加载清单：`appspawn_preload.json`、`appspawn_preload_ets.json`、`appspawn_systemLib.json`；兼容rc：`appspawn.rc` |
| 声明对象 | 孵化服务进程与socket、每应用沙箱挂载拓扑、预加载so清单 |
| 使用者 | init、appspawn沙箱模块、产品定制方 |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 契约语义 | cfg决定5个孵化二进制的进程形态（init按critical规则保活）；沙箱JSON决定应用进程的文件系统视图与权限边界（安全契约） |
| 典型调用流程 | init读cfg→拉起appspawn→appspawn按请求挂载沙箱JSON定义的拓扑→执行应用 |
| 前置条件 | JSON合法；沙箱字段名在解析器支持表内 |
| 后置状态 | 沙箱JSON变更直接影响应用隔离（AGENTS红线：需owner评审） |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 沙箱JSON的src-path-info（uid/gid/mode）即挂载属主授权声明 |
| 错误码 | JSON非法启动期失败；沙箱路径缺失挂载失败进spawn abort链路 |
| 线程与并发 | cfg由init启动期解析；沙箱JSON由孵化流程逐请求消费 |
| 容量与配额 | 受MAX_MSG_TOTAL_LENGTH等消息面间接约束（decPath经消息传递） |
| 稳定性等级 | 沙箱JSON为安全边界（变更需安全评审+产品回归）；cfg字段随init契约 |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | init cfg契约（跨仓）；沙箱机制见 [../knowledge/appspawn-Technology.md](../knowledge/appspawn-Technology.md) 沙箱挂载一节 |
| 下游影响 | 应用进程文件系统视图、目录属主、挂载级别 |
| 平级关联 | dec_api查询的decPath即来自沙箱JSON；新沙箱实现由 `modules/sandbox/sandbox.gni` 的 appspawn_sandbox_new 开关切换 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `appspawn.cfg`（服务声明样例）、`appdata-sandbox.json`（沙箱格式样例） |
| 实现入口 | `modules/sandbox`（JSON解析与挂载）、`standard/appspawn_main.c`（启动参数） |
| IPC接口码/协议 | 无 |
| 测试参考 | `test/unittest/app_spawn_standard_test`、`test/moduletest`（沙箱链路用例） |
