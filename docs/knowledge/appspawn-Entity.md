# 业务实体知识

appspawn 部件核心业务实体的完整知识定义，涵盖静态概念、动态运行、规则约束与代码映射。

## 孵化请求消息（AppSpawnMsgNode / TLV）

### 实体概念
| 子维度 | 内容 |
|---|---|
| 实体名称 | 孕化请求消息（AppSpawnMsgNode，TLV 编码） |
| 实体定义 | 客户端对 appspawn 的一次请求的完整载体：定长头 + 标准 TLV（按类型索引）+ 扩展 TLV（按名追加）+ 可选附带 fd；服务端解码后成为本次孵化的全部输入事实 |
| 核心特征 | 头 `AppSpawnMsg`（`modules/module_engine/include/appspawn_msg.h:135-142`，pack(4)）：`magic=APPSPAWN_MSG_MAGIC(0xEF201234)`、`msgType`、`msgLen`、`msgId`、`tlvCount`、`processName[256]`。标准 TLV 类型（`AppSpawnMsgTlvType`）：TLV_BUNDLE_INFO/MSG_FLAGS/DAC_INFO/DOMAIN_INFO/OWNER_INFO/ACCESS_TOKEN_INFO/PERMISSION/INTERNET_INFO/RENDER_TERMINATION_INFO/CHECK_POINT_INFO；扩展 TLV 名 23 种（"render-cmd"、"AppEnv"、"HspList"、"Overlay"、"ptyName"、"uid" 等，`interfaces/innerkits/include/appspawn.h:307-329`） |
| 类型/分类 | 消息类型 `AppSpawnMsgType` 共 19 种有效消息（`appspawn.h` 的 `AppSpawnMsgType`，另有哨兵 `MAX_TYPE_INVALID`；08895f67 基线，较生成基线新增 MSG_SPAWN_SERVICE_BIN/MSG_SUBSPAWN_CREATE/MSG_SUBSPAWN_SHUTDOWN）：MSG_APP_SPAWN、MSG_SPAWN_NATIVE_PROCESS、MSG_GET_RENDER_TERMINATION_STATUS、MSG_DUMP、MSG_BEGET_CMD、MSG_BEGET_SPAWNTIME、MSG_UPDATE_MOUNT_POINTS、MSG_RESTART_SPAWNER、MSG_DEVICE_DEBUG、MSG_UNINSTALL_DEBUG_HAP、MSG_LOCK_STATUS、MSG_OBSERVE_PROCESS_SIGNAL_STATUS、MSG_LOAD_WEBLIB_IN_APPSPAWN、MSG_UNLOAD_WEBLIB_IN_APPSPAWN、MSG_SPAWN_IMAGE_PROCESS、MSG_SPAWN_WORKER_PROCESS、MSG_SPAWN_SERVICE_BIN、MSG_SUBSPAWN_CREATE、MSG_SUBSPAWN_SHUTDOWN（按 08895f67 全覆盖，无遗漏）|

### 上下文与场景
| 子维度 | 内容 |
|---|---|
| 交互流程 | 创建：客户端 `AppSpawnReqMsgCreate(msgType,processName,&reqHandle)` → `AppSpawnReqMsgSet*`（BundleInfo/AppFlag/DacInfo/DomainInfo/AccessToken/OwnerId/InternetPermissionInfo/AddPermission/AddExtInfo/AddStringInfo/AddFd）→ `AppSpawnClientSendMsg`（socket + SCM_RIGHTS）。接收：`OnReceiveRequest`（`standard/appspawn_service.c:560-616`）分片拼包（`GetAppSpawnMsgFromBuffer`，不完整存 `incompleteMsg` + 5 秒超时）→ `DecodeAppSpawnMsg`（`standard/appspawn_msgmgr.c:264-303`，标准 TLV 填 `tlvOffset[type]`，扩展 TLV 追加 `tlvOffset[TLV_MAX+i]`）→ `ProcessRecvMsg` 按 msgType 分发；SPM 会在 STAGE_PARENT_MSG_DECODE 以内核数据重建整条消息（`RebuildMessageFromSPM`）。销毁：处理完/请求方断开即释放 |
| 状态流转 | 网络字节流（分片）→ 完整消息缓冲 → 解码后的 `AppSpawnMsgNode{connection, msgHeader, tlvCount, tlvOffset[], buffer}` →（SPM 重建替换 buffer）→ 孵化上下文消费；prefork 场景消息本体进 mmap 共享内存由预留进程读取 |

### 规格与约束
| 子维度 | 内容 |
|---|---|
| 业务规则 | 必需 TLV：TLV_BUNDLE_INFO/TLV_MSG_FLAGS/TLV_ACCESS_TOKEN_INFO/TLV_DOMAIN_INFO/TLV_DAC_INFO（`CheckAppSpawnMsg`，`standard/appspawn_msgmgr.c:185-214`）；`bundleName` 不得含 `\` 或 `/`；magic/长度/tlvCount 校验（`CheckRecvMsg` :126-136）；长度上限：单块 4KB（`MAX_MSG_BLOCK_LEN`）、整消息 64KB（`MAX_MSG_TOTAL_LENGTH`）、扩展信息 32KB（`EXTRAINFO_TOTAL_LENGTH_MAX`）、TLV 数 128（`MAX_TLV_COUNT`）、fd 数 16（`APP_MAX_FD_COUNT`）；TLV 4 字节对齐（`APPSPAWN_ALIGN`） |
| 并发约束 | 每连接的接收上下文（`receiverCtx`）由单线程串行处理；`msgId` 用于请求-响应配对 |

### 知识关联
| 子维度 | 内容 |
|---|---|
| 上层依赖 | `AppSpawnReqMsgNode`（客户端侧，含 retryCount/fds/isColdRun，`interfaces/innerkits/client/appspawn_client.h:84-95`） |
| 下游影响 | `AppSpawningCtx`（由消息构造）；消息标志位（64 个 `APP_FLAGS_*`，`appspawn.h:178-228`）驱动孵化行为分支（冷启动/无沙箱/childprocess 等） |
| 平级关联 | `AppSpawnResponseMsg{msgHdr, AppSpawnResult{result, pid, checkPointId}}` 应答；prefork 共享内存文件（`GetMapMem`） |

### 代码与符号
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnMsg`/`AppSpawnTlv`/`AppSpawnTlvExt`/各 TLV 载荷结构（appspawn_msg.h）；`AppSpawnMsgNode`（`standard/appspawn_manager.h:66-72`） |
| 核心方法 | 客户端编码 `AddAppData/AddAppDataEx/CreateBaseMsg/SetFlagsTlv`（`interfaces/innerkits/client/appspawn_msg.c`）；服务端 `DecodeAppSpawnMsg/GetAppSpawnMsgInfo/GetAppSpawnMsgExtInfo/CheckAppSpawnMsg/GetAppSpawnMsgFromBuffer/DumpAppSpawnMsg`（`standard/appspawn_msgmgr.c`） |

## 孵化上下文（AppSpawningCtx）

### 实体概念
| 子维度 | 内容 |
|---|---|
| 实体名称 | 孕化上下文（AppSpawningCtx） |
| 实体定义 | 一次孵化请求在服务端的生命周期载体：持有解码后的消息、fork 管道与 SPM 引用计数状态，孵化完成后转为 `AppSpawnedProcess` 记录 |
| 核心特征 | 结构见 `standard/appspawn_manager.h`（含 `client`（id/flags）、`message` 消息节点、`spmRefAdded` 位图（`SPM_REF_TOKENID 0x01/SPM_REF_UID 0x02`）、`forkCtx` 管道、`isPrefork`/`pid`/`checkPointId` 等字段；无 requestId——其身份由消息头 `msgId`（客户端填充）与服务端连接的 `receiverCtx.nextMsgId` 序号校验）；由 `CreateAppSpawningCtx` 分配并入 `appSpawnQueue` |
| 类型/分类 | 普通孵化（fork 路径）、prefork 转交（消息经共享内存+pipe 交给 apppool）、cold run（argv+mmap 还原，`GetAppSpawningCtxFromArg`） |

### 上下文与场景
| 子维度 | 内容 |
|---|---|
| 交互流程 | 创建：`ProcessSpawnReqMsg` 校验后 `CreateAppSpawningCtx`（`standard/appspawn_appmgr.c`）；使用：STAGE_PARENT_MSG_DECODE（SPM 重建+增引用）→ PRE_FORK → 孵化执行（fork/clone 或 prefork 转交）→ POST_FORK → `AddChildWatcher`（结果超时监控：3s/10s，ASAN 60s）；转记录：`NotifyResToParent` 成功后经 `ProcessMgrHookExecute(STAGE_SERVER_APP_ADD)` 生成 `AppSpawnedProcess`；异常：`OnSpawnAbortUpdateRefCount`（STAGE_SERVER_SPAWN_ABORT）递减 SPM 引用并释放 |
| 状态流转 | 排队 → 孵化中（hook 链）→ 成功（转 spawned 记录）/失败（回错误 result 给客户端 + SPAWN_ABORT hook 清理 + `AppSpawnEnvClear`） |

### 规格与约束
| 子维度 | 内容 |
|---|---|
| 业务规则 | SPM 引用位图与实际内核计数必须对称：abort 路径（OnSpawnAbortUpdateRefCount）在递减循环后整体清零位图，app-exit 路径（OnAppExitUpdateRefCount）逐位在递减成功后清除（均防双重释放）；nweb/isolated 场景额外校验 uid refcount |
| 并发约束 | 全生命周期在服务端单线程内流转；fork 结果经 pipe（O_NONBLOCK）异步回告，超时由 loopevent timer 触发 `WaitChildTimeout`（dump 栈 + kill + APPSPAWN_SPAWN_TIMEOUT） |

### 知识关联
| 子维度 | 内容 |
|---|---|
| 上层依赖 | `AppSpawnMgr`（`g_appSpawnMgr` 单例，`CreateAppSpawnMgr`）；连接任务（connection） |
| 下游影响 | `AppSpawnedProcess`（成功后的记录实体）；cgroup/pidns 等模块在 PRE_FORK/POST_FORK hook 消费上下文 |
| 平级关联 | 孵化请求消息（数据源）；`AppSpawnContent`（服务能力面：runAppSpawn/runChildProcessor/coldStartApp 函数指针，`common/appspawn_server.h:98-120`） |

### 代码与符号
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawningCtx`（`standard/appspawn_manager.h`，含 spmRefAdded）；`AppSpawnContent`（common/appspawn_server.h） |
| 核心方法 | `CreateAppSpawningCtx/DeleteAppSpawningCtx`（`standard/appspawn_appmgr.c`）；`ProcessSpawnReqMsg`/`RunAppSpawnProcessMsg`/`AddChildWatcher`/`WaitChildTimeout`/`WaitChildDied`（`standard/appspawn_service.c`） |

## 已孵化进程记录（AppSpawnedProcess）

### 实体概念
| 子维度 | 内容 |
|---|---|
| 实体名称 | 已孵化进程记录（AppSpawnedProcess；`AppSpawnedProcessInfo` 是 `appspawn_hook.h:38` 为 hook ABI 定义的别名，`ProcessChangeHook` 签名与 modulemgr 接口使用该名，test/mock 亦沿用；生产结构体类型名为 AppSpawnedProcess） |
| 实体定义 | 孵化成功后服务端维护的子进程台账：pid、进程名、uid/tokenId（SPM 清理用）、kill 原因等；是死亡通知、cgroup 管理、dump、devicedebug kill 的检索对象 |
| 核心特征 | 按 pid 有序插入 `appQueue`（`AddSpawnedProcess`，`standard/appspawn_appmgr.c:155-181`）；nweb 死亡进程移入 `diedQueue`（上限 `MAX_DIED_PROCESS_COUNT=5`，淘汰最旧）供终止状态查询；含 `spmRefAdded` 位图 |
| 类型/分类 | 普通应用记录与渲染进程记录（后者有 diedQueue 二段生命周期） |

### 上下文与场景
| 子维度 | 内容 |
|---|---|
| 交互流程 | 添加：STAGE_SERVER_APP_ADD（cgroup 按 uid 归组）；查询：`GetSpawnedProcess(pid)`/`GetSpawnedProcessByName(name)`（devicedebug kill、dump）；移除：SIGCHLD → `HandleDiedPid`（`standard/appspawn_service.c:195-224`）→ `SetKillReasonFromStatus`（REASON_SIGNAL_KILL/EXIT）→ `WriteSignalInfoToFd`（JSON 通知 AbilityManagerService）→ STAGE_SERVER_APP_DIED（hisysevent PROCESS_EXIT）→ STAGE_SERVER_APP_CLEANUP（SPM 减引用、kill reason 上报 /dev/sysload）→ `TerminateSpawnedProcess` |
| 状态流转 | 存活（appQueue）→ 死亡（nweb：diedQueue 保留 ≤5 条；其余：直接释放）；孵化中连续 5 次（`MAX_CRASH_TIME`）崩溃触发 appspawn 自重启（`APPSPAWN_MAX_FAILURES_EXCEEDED`） |

### 规格与约束
| 子维度 | 内容 |
|---|---|
| 业务规则 | `KillAndWaitStatus`（3ms 轮询、1s 超时 `EXIT_APP_TIMEOUT`，超时 `DumpProcessSpawnStack`）；appspawn 收 SIGTERM 时 `StopAppSpawn` kill 全部记录进程再退出 |
| 并发约束 | 记录增删查全在单线程；pidfd watcher（`SYS_pidfd_open`+`PIDFD_NONBLOCK`，nwebspawn 跳过）与 signalfd 双通道感知死亡 |

### 知识关联
| 子维度 | 内容 |
|---|---|
| 上层依赖 | `AppSpawnMgr` 的 appQueue/diedQueue |
| 下游影响 | SpawnListenFd 通知（AbilityManagerService）；hisysevent；cgroup 目录清理（ProcessMgrRemoveApp） |
| 平级关联 | `AppSpawningCtx`（前身）；`AppDacInfo`/tokenId（SPM 清理入参） |

### 代码与符号
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnedProcess`（`standard/appspawn_manager.h:131`，含 spmRefAdded；`AppSpawnedProcessInfo` 是 appspawn_hook.h 的 hook ABI 别名） |
| 核心方法 | `AddSpawnedProcess/GetSpawnedProcess/GetSpawnedProcessByName/TerminateSpawnedProcess/KillAndWaitStatus/ProcessTerminationStatusMsg`（`standard/appspawn_appmgr.c`）；`HandleDiedPid/ProcessSignal/StopAppSpawn`（`standard/appspawn_service.c`） |

## prefork 预留进程（apppool）

### 实体概念
| 子维度 | 内容 |
|---|---|
| 实体名称 | 预留进程（prefork 预创建子进程，进程名 "apppool"） |
| 实体定义 | 服务端预先 fork、阻塞等待指令的空白子进程；孵化请求到达时它 fork 出真正的应用进程，从而把 fork 成本移出关键路径 |
| 核心特征 | 进程名 `prctl(PR_SET_NAME,"apppool")`（宏 `PREFORK_PROCESS "apppool"`，`standard/appspawn_service.c:56`）；持有 parentToChildFd/childToParentFd 双管道（`ForkAndRegisterFds` :1141-1194，注册进 `spawningFdsQueue`）；等待消息 `AppSpawnPipeMsg`（preforkMsg{id,flags,msgLen} / unlockMsg{uid}） |
| 类型/分类 | 单保留（一个 appspawn 主进程同时只保留一个），非进程池；prefork 解锁复用（一级）为第二用途 |

### 上下文与场景
| 子维度 | 内容 |
|---|---|
| 交互流程 | 创建：`AppSpawnProcessMsgForPrefork`（:1435-1472）→ `PreparePreforkMsg`（mmap `GetMapMem(clientId,"prefork",...)` + `WritePreforkMsg`）→ 子进程 `PreforkChildLoop`（:1214-1252）：清继承 fd → 设名 "apppool" → 阻塞读 pipe → 分发 MSG_APP_SPAWN（`HandlePreforkForkMsg` :1084-1125：恢复 client、取回 childToParentFd、从 mmap 读消息、`ProcessExit(AppSpawnChild(...))`——该 prefork 子进程 pid 即应用 pid）或 MSG_LOCK_STATUS（`HandlePreforkUnlockMsg`，一级解锁）；补建：每次消费后 `ProcessPreFork`（:1269-1281）重建下一个 |
| 状态流转 | 创建 → 空闲等待（pipe 阻塞读）→ 收到孵化指令 → 自身成为应用父链一部分（fork 出应用）→ 退出；异常：`CleanupPreforkChild`（kill + 清 fd） |

### 规格与约束
| 子维度 | 内容 |
|---|---|
| 业务规则 | 启用条件四连：编译宏 `APPSPAWN_SUPPORT_PREFORK` + 参数 `persist.sys.prefork.enable`（默认 true）+ MODE_FOR_APP_SPAWN + `IsBootFinished()`（`bootevent.boot.completed`）且非冷启动、非 APP_FLAGS_CHILDPROCESS；reservedPid 与普通 spawned 记录区分（死亡时先判 reservedPid 清理） |
| 并发约束 | 预留进程自身单线程阻塞读；fd 经 `AppSpawnFds`/`SpawningFdType`（TYPE_CHILD_PARENT/TYPE_PARENT_CHILD/TYPE_KILL_REASON_FD 等，`standard/appspawn_fd_manager.h:48-76`）统一管理，防 fd 泄漏 |

### 知识关联
| 子维度 | 内容 |
|---|---|
| 上层依赖 | `AppSpawnMgr.spawningFdsQueue`；共享内存文件（`/data/service/el1/startup/appspawn/prefork_<clientId>`） |
| 下游影响 | 应用进程（直接 fork 来源）；解锁挂载一级（`TryLevel1PreforkUnlock`） |
| 平级关联 | cold run（互补的加速路径）；`AppSpawnContent.enablePerfork` 开关 |

### 代码与符号
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnPreforkMsg`/`AppSpawnUnlockMsg`/`AppSpawnPipeMsg`（`common/appspawn_server.h:75-96`）；`AppSpawnFds`（appspawn_fd_manager.h） |
| 核心方法 | `AppSpawnProcessMsgForPrefork/PreparePreforkMsg/SendPipeMsgToChild/ForkAndRegisterFds/PreforkChildLoop/HandlePreforkForkMsg/ProcessPreFork/CleanupPreforkChild/IsSupportPrefork`（`standard/appspawn_service.c`） |

## 应用沙箱配置（appdata-sandbox.json 实体）

### 实体概念
| 子维度 | 内容 |
|---|---|
| 实体名称 | 应用沙箱配置（AppSandbox 配置文档） |
| 实体定义 | 描述"某类应用在沙箱内应看到哪些挂载/链接/策略"的 JSON 文档；加载后按 common/individual/permission 段为每个孵化请求生成挂载计划 |
| 核心特征 | 顶层五段（`modules/sandbox/normal/sandbox_def.h:62-74` 段名常量）：`create-only-on-demand`、`common`（app-base/app-resources/app-nocheck 子段）、`individual`（按包名，含 appIdentifier）、`permission`（约 40 个 `ohos.permission.*` 键，授权 gids/dec-paths 挂载）、`debug`。挂载字段：`sandbox-root`、`mount-paths/mount-files`（src-path/sandbox-path/sandbox-flags/fs-type/options/dest-mode...）、`symbol-links`、`dec-paths/dec-readonly-paths`、`gids`、`top-sandbox-switch` 等 |
| 类型/分类 | 主配置 `appdata-sandbox.json`（60KB）+ 附加配置：`appdata-sandbox64.json`（64 位）、`appdata-sandbox-asan.json`（ASAN，构建期由 `etc/sandbox/appdata_sandbox_fixer.py` 合入）+ 独立 `appdata-sandbox-isolated.json`（隔离进程） |

### 上下文与场景
| 子维度 | 内容 |
|---|---|
| 交互流程 | 加载：STAGE_SERVER_PRELOAD → `SandboxCommon::LoadAppSandboxConfigCJson`（`modules/sandbox/normal/`，读 `etc/sandbox` 目录策略下主配置+isolated 配置；分身授权另读 `etc/clone_app/clone_app_download_folder.json`）；消费：STAGE_CHILD_EXECUTE → `SetAppSandboxProperty`（`appspawn_sandbox_manager.cpp:26-63`）按序 `SetCommonAppSandboxProperty`（common）→ `SetPrivateAppSandboxProperty`（individual）→ `SetPermissionAppSandboxProperty`（permission）→ 反向权限段 → overlay/资源段 → `ChangeCurrentDir` 切根；debug HAP 在 PRE_FORK 先 `InstallDebugSandbox`（`/mnt/debugtmp/<uid>/debug_hap/...`） |
| 状态流转 | 文件 → cJSON 内存树（服务全程持有）→ 每次孵化按占位符（`<currentUserId>`、`<PackageName>`、`<variablePackageName>` 等，sandbox_def.h:121-132）展开成具体挂载动作；服务退出 `FreeAppSandboxConfigCJson` |

### 规格与约束
| 子维度 | 内容 |
|---|---|
| 业务规则 | 沙箱根模板 `/mnt/sandbox/<currentUserId>/<PackageName>`；APP_FLAGS_NO_SANDBOX 跳过；APP_FLAGS_IGNORE_SANDBOX 忽略挂载失败；nweb 走 `SetAppSandboxPropertyNweb`（根 `/mnt/sandbox/com.ohos.render/`）；`NeedNetworkIsolated` 时附加 CLONE_NEWNET；DEC 策略按 permission 段下发（/dev/dec，批 ≤8 条） |
| 并发约束 | 配置只读共享；挂载动作发生在子进程上下文（fork 后），不污染服务端 namespace |
| 安全约束 | 配置文件是应用隔离边界（安装到 `/etc/sandbox`），修改需枚举全部消费方/挂载级别组合并自验证（AGENTS 铁律） |

### 知识关联
| 子维度 | 内容 |
|---|---|
| 上层依赖 | `SandboxCore`（全静态类，`sandbox_core.h`）；`LoadAppSandboxConfigCJson` |
| 下游影响 | 子进程挂载视图；DEC 设备策略；`RegisterExpandSandboxCfgHandler` 扩展段处理器 |
| 平级关联 | SPM/tokenId（permission 段判权依据）；init 仓 system/chipset 沙箱（概念对照，机制同为 namespace） |

### 代码与符号
| 子维度 | 内容 |
|---|---|
| 核心类 | `SandboxCore`/`SandboxCommon`（`modules/sandbox/normal/`）；段名/占位符常量（`sandbox_def.h`） |
| 核心方法 | `LoadAppSandboxConfigCJson/SetAppSandboxProperty/DoAllMntPointsMount/DoAllMntPointsMountNocheck/DoAllSymlinkPointslink/SetCommonAppSandboxProperty/SetPrivateAppSandboxProperty/SetPermissionAppSandboxProperty/InstallDebugSandbox/UninstallDebugSandbox/EnableSandboxNamespace`（`modules/sandbox/normal/sandbox_core.*`、`appspawn_sandbox_manager.cpp`）；DEC：`SetDecWithDir/SetDecPolicyWithPermission/SetDecDenyWithDir`（SandboxCore 静态方法，`sandbox_core.cpp`；全局策略函数在 `sandbox_dec.c`） |

## 客户端连接（AppSpawnClient / 白名单连接）

### 实体概念
| 子维度 | 内容 |
|---|---|
| 实体名称 | 客户端连接（连接任务 + 客户端身份） |
| 实体定义 | 一次 accepted 的 socket 连接及其身份上下文（uid 白名单判定结果、消息接收缓冲）；服务端视角每个 AbilityManagerService 进程一条长连接复用 |
| 核心特征 | 服务端：loopevent stream 任务 + `receiverCtx`（分片缓冲、`incompleteMsg`、5 秒拼包超时）；身份经 `getsockopt(SO_PEERCRED)` 获取；`AppSpawnClient{id, flags}`（`common/appspawn_server.h:66-69`）作为孵化请求的客户端标识（flags：APP_COLD_START 0x01、APP_ASAN_DETECTOR 0x02、APP_DEVELOPER_MODE 0x04、APP_JITFORT_MODE 0x08、APP_BEGETCTL_BOOT 0x400） |
| 类型/分类 | 客户端类型 `AppSpawnClientType`（`interfaces/innerkits/client/appspawn_client.h:57-65`）：APPSPAWN/NWEBSPAWN/CJAPPSPAWN/NATIVESPAWN/HYBRIDSPAWN/APPSPAWNDF 六类实例（全局 `g_clientInstance[CLIENT_MAX]`） |

### 上下文与场景
| 子维度 | 内容 |
|---|---|
| 交互流程 | 建立：init 预建 socket → `CreateAppSpawnServer`（`GetControlSocket` + `LE_CreateStreamServer`，`standard/appspawn_service.c:1772-1794`）→ `OnConnection`（:483-521）：accept → SO_PEERCRED → `OnConnectionUserCheck(cred.uid)`（:460-481：白名单 {0,3350,5523,1090}；shell(2000) 需开发者模式）→ 拒绝即 `LE_CloseStreamTask`；数据：`OnReceiveRequest` 分片拼包 + `MsgDevicedebugCheck`（shell 连接仅 MSG_DEVICE_DEBUG）；关闭：客户端主动断开或服务停止 |
| 状态流转 | 建连（鉴权通过）→ 消息交互（多请求复用）→ 断开（缓冲释放）；客户端库侧：`AppSpawnClientInit` 惰性建连 + 重试（2 次、200ms 间隔；cjappspawn 超时 10s） |

### 规格与约束
| 子维度 | 内容 |
|---|---|
| 业务规则 | 白名单 uid 集合是安全边界（root/app_fwk_update/foundation/storage_manager + 开发者 shell）；DF 变体经 `AppSpawnClientSendMsgDfControl` 白名单分流到 AppSpawndf socket；超时上下界 2~120 秒（`APPSPAWN_CLIENT_TIMEOUT_MIN/MAX`） |
| 并发约束 | 多连接并发到达、单线程串行处理；每连接接收上下文独立 |
| 安全约束 | ucred 来自内核（SO_PASSCRED），不可由消息伪造；shell 权限收窄到 devicedebug 单一消息类型 |

### 知识关联
| 子维度 | 内容 |
|---|---|
| 上层依赖 | init 预建的 socket（cfg socket 段）；loopevent stream 任务 |
| 下游影响 | 孵化请求消息（经连接到达）；`SpawnListenFd`（经连接传来的管道） |
| 平级关联 | 客户端库 `AppSpawnReqMsgMgr`（线程安全管理层）；`AppSpawnResponseMsg` 应答路径 |

### 代码与符号
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnClient`（common/appspawn_server.h）；`AppSpawnClientType`/`AppSpawnReqMsgMgr`（appspawn_client.h） |
| 核心方法 | `CreateAppSpawnServer/OnConnection/OnConnectionUserCheck/OnReceiveRequest/HandleRecvMessage/MsgDevicedebugCheck`（`standard/appspawn_service.c`）；客户端 `AppSpawnClientInit/AppSpawnClientDestroy/AppSpawnClientSendMsg/CreateClientSocket/ClientSendMsg/SpawnListen`（`interfaces/innerkits/client/appspawn_client.c`） |
