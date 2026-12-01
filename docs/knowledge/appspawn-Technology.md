# 技术术语知识

appspawn 部件核心技术框架和机制的知识定义，涵盖价值认知、原理、使用方式和代码关联。

## TLV 消息协议（编码/解码/分片/fd 传递）

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 孵化请求字段多且可变（bundle/DAC/tokenId/权限/环境/渲染命令...），固定结构无法扩展；还需随消息传 fd；消息可能超过单次 socket 读缓冲 |
| 技术目标 | 自描述、可扩展、可校验的二进制协议；支持分片重组与 SCM_RIGHTS 带外 fd |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 头 `AppSpawnMsg`（pack(4)：magic 0xEF201234、msgType、msgLen、msgId、tlvCount、processName[256]）+ TLV 块序列。标准 TLV 头 `AppSpawnTlv{tlvLen,tlvType}`（类型枚举 0..TLV_MAX，解码后按 `tlvOffset[type]` 直接索引）；扩展 TLV 头 `AppSpawnTlvExt{tlvLen,tlvType,dataLen,dataType,tlvName[32]}`（按名追加到 `tlvOffset[TLV_MAX+i]`）。对齐 `APPSPAWN_ALIGN(len)`（4 字节）。分片：`RECV_BLOCK_LEN=1024` 每块、单 TLV 块 ≤4KB、整消息 ≤64KB、扩展信息 ≤32KB、TLV ≤128 个；`GetAppSpawnMsgFromBuffer`（`standard/appspawn_msgmgr.c:305-356`）拼装，不完整存 `receiverCtx.incompleteMsg` 并挂 5 秒定时器（`MAX_WAIT_MSG_COMPLETE`）。fd：`HandleRecvMessage`（`standard/appspawn_service.c:409-458`）经 recvmsg 辅助数据 SCM_RIGHTS 收取 ≤`APP_MAX_FD_COUNT=16` 个（仅首块附带）。客户端编码为对称实现（`interfaces/innerkits/client/appspawn_msg.c`：`CreateBaseMsg/AddAppData/AddAppDataEx/AddAppDataToBlock/AddAppDataToTail/SetFlagsTlv`） |
| 关键流程 | 发送（客户端）：`AppSpawnClientSendMsg` → `ClientSendMsg`（重试 2 次、间隔 200ms；超时按客户端类型 2~120s）→ `WriteMessage`（SCM_RIGHTS 只随首块）；接收（服务端）：`OnReceiveRequest` → `CheckRecvMsg`（magic/长度/tlvCount，:126-136）→ `DecodeAppSpawnMsg` → `CheckAppSpawnMsg`（必需 TLV 五项 + bundleName 字符校验） |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 客户端（`interfaces/innerkits/include/appspawn.h`，34 个导出符号由 `libappspawn_client.versionscript` 限定）：`AppSpawnClientInit/Destroy/SendMsg`、`AppSpawnReqMsgCreate/Free`、`AppSpawnReqMsgSetBundleInfo/SetAppFlag/SetAppDacInfo/SetAppDomainInfo/SetAppAccessToken/SetAppOwnerId/SetAppInternetPermissionInfo/AddPermission/AddExtInfo/AddStringInfo/AddFd/SetCheckpointInfo`；扩展 TLV 名宏（"render-cmd"、"AppEnv"、"HspList"、"ptyName" 等 23 个） |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnMsg`/`AppSpawnTlv`/`AppSpawnTlvExt`/TLV 载荷结构（`modules/module_engine/include/appspawn_msg.h`）；`AppSpawnMsgNode`（`standard/appspawn_manager.h:66-72`） |
| 核心成员 | `INVALID_OFFSET 0xffffffff`；消息标志位 64 个（`APP_FLAGS_*`，appspawn.h:178-228） |
| 核心方法 | 服务端 `DecodeAppSpawnMsg/GetAppSpawnMsgInfo/GetAppSpawnMsgExtInfo/CheckAppSpawnMsg/CheckRecvMsg/GetAppSpawnMsgFromBuffer/DumpAppSpawnMsg/RebuildAppSpawnMsgNode`（`standard/appspawn_msgmgr.c`）；SPM 重建 `modules/spm/tlv_builder.c` |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | 分片拼包超时 5 秒；fd 只随首块传递 |
| 并发约束 | 每连接接收上下文单线程串行；请求-响应按 msgId 配对 |
| 安全约束 | 协议布局（pack(4)）与 magic 是跨版本线上格式，修改需兼容检查（AbilityManagerService 与本仓可能异版本）；bundleName 过滤 `\` 与 `/` 防路径注入 |

## 服务端单线程事件循环与连接管理

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | appspawn 以 root 运行且能任意 setuid，必须严控谁能连接；同时 fork/setuid 序列要求进程单线程 |
| 技术目标 | 用一个事件循环承载全部 IO/信号/定时器，并在初始化完成点硬性校验线程数 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 复用 init 仓 loopevent：`AppSpawnRun`（`standard/appspawn_service.c:1952-1976`）`LE_CreateSignalTask`+`LE_AddSignal(SIGCHLD/SIGTERM)` → appspawn/hybridspawn 模式 `sched_setscheduler(0,SCHED_FIFO,1)` → `LE_RunLoop` → 退出时 STAGE_SERVER_EXIT + `AppSpawnDestroyContent`。初始化（`StartSpawnService` :2084-2131）顺序：加载 common 模块 → ASAN 模块 → `AppSpawnCreateContent`（建 `AppSpawnMgr` 单例；非 cold 模式 `CreateAppSpawnServer`：`GetControlSocket(socketName)` 取 init 预建 socket + `LE_CreateStreamServer`）→ `enablePerfork=IsEnablePrefork()`（`persist.sys.prefork.enable`）→ 按模式加载模块目录 → STAGE_SERVER_PRELOAD → `CheckSingleThread()`（:2024-2065：遍历 `/proc/self/task`，>1 线程即 LOGF+abort）→ 注册 AppSpawnClearEnv → 写 `bootevent.appspawn.started`（重试）。连接管理：`OnConnection`（accept + SO_PEERCRED + `OnConnectionUserCheck` 白名单 uid {0,3350,5523,1090} + 开发者模式 shell 2000） |
| 关键流程 | 启动自检：`main` 里 `CheckPreload`（`standard/appspawn_main.c:54-83`）确保 LD_PRELOAD 含 `libappspawn_helper.z.so`（APPSPAWN_HELPER 变体 hook exit→quick_exit），否则 execv 重启自身；kickdog 10 秒循环 timer 看护主循环 |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 无外部 API。运维接口：MSG_DUMP（进程内 dump）、`begetctl` appspawntime 查询（MSG_BEGET_SPAWNTIME 回 min/max spawn time） |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnMgr`/`AppSpawnContent`（`common/appspawn_server.h`） |
| 核心成员 | `content->enablePerfork`、`content->signalFd`（SpawnListenFd 管道）、`appQueue/diedQueue` |
| 核心方法 | `main`/`GetAppSpawnStartArg`/`CheckPreload`（appspawn_main.c）；`StartSpawnService/AppSpawnRun/CheckSingleThread/CreateAppSpawnServer/OnConnection/OnConnectionUserCheck/OnReceiveRequest/ProcessRecvMsg`（appspawn_service.c） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | socket 由 init 预建（cfg socket 段），本进程不 bind；cold 模式不建 server（argv 传真相） |
| 并发约束 | 任何线程引入都会被 `CheckSingleThread` abort（测试宏 APPSPAWN_TEST 下豁免）；异步需求全部 loopevent 化 |
| 安全约束 | 白名单与 ucred 校验不可绕过；shell 仅开发者模式 + 仅 MSG_DEVICE_DEBUG |

## 孵化主流程（fork/clone 与子进程阶段链）

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 应用进程必须在 exec 框架入口前完成沙箱、身份、能力、签名、调度等十余项设置，且部分设置失败需安全中止 |
| 技术目标 | 以"父进程 hook 链 + fork/clone + 子进程 hook 链 + pipe 回报"的固定流水线完成孵化，全程可插拔、可观测 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 父侧 `ProcessSpawnReqMsg`（`standard/appspawn_service.c:1523-1578`）：`CheckAppSpawnMsg` → `CreateAppSpawningCtx` → STAGE_PARENT_MSG_DECODE（HOOK_STOP_WHEN_ERROR）→ STAGE_PARENT_PRE_FORK（HOOK_STOP_WHEN_ERROR；sandbox 模块在此安装 debug 沙箱）→ `RunAppSpawnProcessMsg`（:1503-1513：boot 完成且支持 prefork 走 `AppSpawnProcessMsgForPrefork`，否则 `NormalSpawnChild`）→ STAGE_PARENT_POST_FORK → `AddChildWatcher`（超时 3s/冷启动 10s，ASAN 60s）。fork 实现（`common/appspawn_server.c:199-223` `AppSpawnProcessMsg`）：nwebspawn 用 `clone(CloneAppSpawn,...)`（gpu 进程 `CLONE_NEWNET|SIGCHLD`，否则 `content->sandboxNsFlags|SIGCHLD`；子入口 `CloneAppSpawn`→`ffrt_child_init()`→`AppSpawnChild`）；其余 `fork()`（`AppSpawnForkChildProcess`，fork 耗时 >30ms 告警）。子侧 `AppSpawnChild`（:86-137）阶段链：STAGE_CHILD_PRE_COLDBOOT（进程名/token/清环境）→ APP_COLD_START 则 `AppSpawnColdStartApp`（cold run）→ STAGE_CHILD_EXECUTE（沙箱+属性，失败 NotifyResToParent+EnvClear）→ STAGE_CHILD_PRE_RELY →（非 appspawn 模式先回报）`NotifyResToParent(content,client,0)`（向 fork pipe 写结果）→ STAGE_CHILD_POST_RELY → `content->runChildProcessor(content,client)`（ace：`RunChildThread` 进 ArkUI 运行时 / MSG_SPAWN_NATIVE_PROCESS 走 `RunChildByRenderCmd` execvp；nweb/native 各自注册）；失败路径 `AppSpawnEnvClear`（STAGE_CHILD_PRE_RUN）+ `ProcessExit`（quick_exit(0)，:51-65；APPSPAWN_HELPER 下 exit 被 hook 强制走此函数） |
| 关键流程 | 孵化管道 `InitForkContext`（pipe + O_NONBLOCK，:695-708）；结果 watcher `LE_StartWatcher`（WATCHER_ONCE）+ 超时 timer；孵化中崩溃 `WaitChildDied`（连续 5 次 `MAX_CRASH_TIME` → 自重启 + 上报 `APPSPAWN_MAX_FAILURES_EXCEEDED`）、超时 `WaitChildTimeout`（`DumpSpawnStack` + kill + APPSPAWN_SPAWN_TIMEOUT） |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 客户端 `AppSpawnClientSendMsg`；模块侧 `RegChildLooper(content, loop)`（注册变体专属 runChildProcessor）；hook 注册见"Hook 引擎"机制 |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnContent`（runAppSpawn/runChildProcessor/coldStartApp/notifyResToParent 四函数指针）；`AppSpawningCtx` |
| 核心成员 | `content->sandboxNsFlags`、`longProcName`、`mode` |
| 核心方法 | `ProcessSpawnReqMsg/NormalSpawnChild/InitForkContext/AddChildWatcher/WaitChildDied/WaitChildTimeout/AppSpawnColdStartApp/NotifyResToParent`（appspawn_service.c）；`AppSpawnProcessMsg/AppSpawnChild/CloneAppSpawn/NwebSpawnCloneChildProcess/AppSpawnForkChildProcess/ProcessExit/AppSpawnEnvClear`（`common/appspawn_server.c`）；变体注册 `PreLoadAppSpawn/PreLoadNwebSpawn/PreLoadNativeSpawn`（`modules/ace_adapter/ace_adapter.cpp`、`modules/nweb_adapter/nwebspawn_adapter.cpp`、`modules/native_adapter/native_adapter.cpp`） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | nwebspawn 的 clone 路径依赖 ArkWeb 预留地址空间（PreLoadNwebSpawn 时完成，晚到请求无法享受）；APP_FLAGS_CHILDPROCESS 场景不走 prefork |
| 并发约束 | hook 链串行；子进程回报只经 pipe（O_NONBLOCK，不阻塞父循环） |
| 安全约束 | STAGE_CHILD_EXECUTE 失败必须中止并回报，不得带半成品身份 exec；属性设置顺序见"子进程属性设置链" |

## 启动加速：prefork 与 cold run

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 应用启动关键路径上的 fork + 库初始化耗时影响体验（SPAWN_DURATION 阈值 200ms 即上报）；ASAN/调试形态更慢 |
| 技术目标 | 把 fork 或 exec 的成本前移到空闲期：prefork 预留一个已 fork 的空白进程；cold run 预备一个已 exec 的专用进程 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | prefork：`AppSpawnProcessMsgForPrefork`（`standard/appspawn_service.c:1435-1472`）→ `PreparePreforkMsg`（mmap `GetMapMem(clientId,"prefork",...)` 写消息，文件 `/data/service/el1/startup/appspawn/prefork_<clientId>`）→ `SendPipeMsgToChild`（`AppSpawnPipeMsg{MSG_APP_SPAWN,{id,flags,msgLen}}`）→ `TransferPreforkFdToForkCtx`；预留进程 `PreforkChildLoop`（:1214-1252）阻塞读 pipe，收到孵化指令后 `HandlePreforkForkMsg`（:1084-1125）在本进程内还原 client id/flags、取回 childToParentFd、从 mmap 读取消息并调用 `AppSpawnChild` 后 `ProcessExit`——预留进程就地变身为应用进程（其 pid 即应用 pid，父进程始终是 appspawn 主进程，不存在第二次 fork）；每消费一个 `ProcessPreFork`（:1269-1281）补建。启用门槛：`IsSupportPrefork`（:1474-1492）= 编译宏 + `persist.sys.prefork.enable` + MODE_FOR_APP_SPAWN + 非冷启动 + 非 childprocess；且 `IsBootFinished()`（`bootevent.boot.completed`）。cold run：客户端带 APP_COLD_START；服务端 `AppSpawnColdStartApp`（:1825-1871）把消息写共享内存（`/data/service/el1/startup/<spawnName>/<processName>_<clientId>`）后 `execv(path, [path,"-mode",<spawn>_cold,"-fd",fd,flags,msgSize,"-param",processName,clientId])`；新进程 `GetAppSpawningCtxFromArg` 从 argv+mmap 还原 → AppSpawnChild 阶段链 |
| 关键流程 | 双管道 `ForkAndRegisterFds`（:1141-1194）：childToParentFd/parentToChildFd 注册进 `spawningFdsQueue`（`standard/appspawn_fd_manager.c`），杜绝 fd 泄漏；失败清理 `CleanupPreforkChild` |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 产品开关 `persist.sys.prefork.enable`（默认 true）；客户端 `AppSpawnReqMsgSetAppFlag(APP_FLAGS_COLD_BOOT)` 走 cold run；appspawntime（MSG_BEGET_SPAWNTIME）观测 min/max 孵化耗时 |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnPreforkMsg`/`AppSpawnPipeMsg`（common/appspawn_server.h）；`AppSpawnFds`（appspawn_fd_manager.h） |
| 核心成员 | `PREFORK_PROCESS "apppool"`；`content->enablePerfork`；`content->reservedPid` |
| 核心方法 | `AppSpawnProcessMsgForPrefork/PreparePreforkMsg/WritePreforkMsg/SendPipeMsgToChild/PreforkChildLoop/HandlePreforkForkMsg/HandlePreforkUnlockMsg/ProcessPreFork/CleanupPreforkChild/IsSupportPrefork/AppSpawnColdStartApp/AppSpawnColdRun/GetAppSpawningCtxFromArg`（appspawn_service.c） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | prefork 是"单保留"不是池；boot 未完成前不启用；共享内存依赖 `/data/service/el1/startup` 目录（appspawn.cfg 的 boot job 预建） |
| 并发约束 | 预留进程阻塞读 pipe，不参与服务端循环；reservedPid 死亡走专门清理分支 |
| 安全约束 | mmap 消息文件属 appspawn 私有目录；clientId 仅用于 mmap 文件命名（prefork_<clientId>）与 pipe 消息身份还原（防跨请求错配），不构成独立校验机制 |

## Hook 引擎与模块系统（module_engine / modulemgr）

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 沙箱、权限、预加载、ASAN、可观测等能力随产品形态增减，且分属 5 个变体的不同组合，硬编码无法维护 |
| 技术目标 | 以"阶段 + 优先级"的 hook 总线与自注册模块库承载全部可变能力，主流程零差异化 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 阶段枚举 `AppSpawnHookStage`（`modules/module_engine/include/appspawn_hook.h:57-84`）：SERVER 期（PRELOAD=10/LOCK/ARKWEB_PRELOAD/ARKWEB_UNLOAD/EXIT/APP_ADD/APP_CLEANUP/APP_DIED/SPAWN_ABORT）、PARENT 期（PRE_FORK=20/POST_FORK=21/PRE_RELY=22/POST_RELY=23/MSG_DECODE/UNINSTALL/BOOT_IMG）、CHILD 期（PRE_COLDBOOT=30/EXECUTE/PRE_RELY/POST_RELY/PRE_RUN）。优先级 `HOOK_PRIO_HIGHEST=1000 → COMMON=2000 → DFX_PRELOAD=2500 → SANDBOX=3000 → SANDBOX_MARK_PATH=3500 → PROPERTY=4000 → LOWEST=5000`。注册 API：`AddServerStageHook(stage,prio,hook)`、`AddPreloadHook(prio,hook)`（=SERVER_PRELOAD 封装）、`AddAppSpawnHook(stage,prio,hook)`、`AddProcessMgrHook(stage,prio,hook)`；扩展设施 `RegChildLooper`、`AddVariableReplaceHandler`、`RegisterExpandSandboxCfgHandler`、扩展数据 `ExtDataType{EXT_DATA_NAMESPACE/EXT_DATA_CLONE_APP_GRANT/EXT_DATA_PATH_MARK}`。模块加载：`AppSpawnLoadAutoRunModules(moduleType)`（目录映射 `modules/modulemgr/appspawn_modulemgr.c:29-40`：MODULE_APPSPAWN→`appspawn/appspawn`、MODULE_NWEBSPAWN→`appspawn/nwebspawn`、MODULE_COMMON→`appspawn/common`、MODULE_NATIVESPAWN→`appspawn/nativespawn`）经 ModuleMgrScan 装 `.so`；模块用 `MODULE_CONSTRUCTOR`（constructor 属性封装）自注册。执行器（`modules/modulemgr/appspawn_modulemgr.c`）：`ServerStageHookExecute`（TRAVERSE_STOP_WHEN_ERROR）、`AppSpawnHookExecute(stage,flags,...)`（HOOK_STOP_WHEN_ERROR=0x2）、`ProcessMgrHookExecute`；执行前后计时（PreHookExec/PostHookExec 记 min/max spawn time）。导出面：`modules/module_engine/stub/libappspawn.stub.json`（18 符号）→ 三形态产物：`libappspawn_module_engine`（模块开发 stub）、`libappspawn_stub_versionscript`（主程序链接版本脚本）、`libappspawn_stub_empty`（空 .so 满足加载） |
| 关键流程 | ASAN 检测模块运行时安装：`AppSpawnModuleMgrInstall(ASAN_MODULE_PATH)`（`/system/lib64/appspawn/libappspawn_asan`）；begetctl 模块管理经 control_fd 与 init 的 modulectl（另一仓） |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | `modules/module_engine/include/appspawn_hook.h`（全部注册宏与枚举）；引擎符号只可调 stub json 内 18 个（AddServerStageHook/AddProcessMgrHook/AddAppSpawnHook/AppSpawnHookExecute/AppSpawnEnvClear/GetAppSpawnMsgInfo/GetAppSpawnMsgExtInfo/CheckAppSpawnMsgFlag(s)(Set)/RegChildLooper/MakeDirRec/AddVariableReplaceHandler/GetSpawnedProcess/DumpAppSpawnMsg/AppSpawnDump/RegisterExpandSandboxCfgHandler/GetAppSpawnMgr） |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnMgr`；hook 函数签名三型（ServerStageHook/AppSpawnHook/ProcessChangeHook，appspawn_hook.h:102-120） |
| 核心成员 | `HOOK_STOP_WHEN_ERROR`；`EXPAND_CFG_HANDLER_PRIO_START=3` |
| 核心方法 | `ServerStageHookExecute/AppSpawnHookExecute/ProcessMgrHookExecute/AppSpawnExecuteClearEnvHook/AppSpawnExecuteSpawningHook/AppSpawnExecutePreReplyHook/AppSpawnExecutePostReplyHook`（`modules/modulemgr/appspawn_modulemgr.c`）；`AppSpawnLoadAutoRunModules/AppSpawnModuleMgrInstall`（同目录） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | 模块安装目录按变体划分（common 目录全变体共享）；阶段枚举取值连续、执行按 (stage,prio) 升序 |
| 并发约束 | hook 在单线程内同步执行；模块 constructor 在 dlopen 时同步跑，不得阻塞 |
| 安全约束 | STAGE_*/HOOK_PRIO_* 是 ABI（重排/改名即破坏外部模块）；主程序导出面被 versionscript 限定为 stub 清单，绕过=不可加载 |

## 应用沙箱挂载机制（namespace + 段式配置 + DEC）

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 应用间、应用与系统间必须目录隔离；不同权限的应用需要不同的挂载集合；锁屏态还要求可按需收窄 |
| 技术目标 | 按消息身份（userId/包名/权限）从统一配置生成私有 mount namespace 与 DEC 路径策略 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 配置加载（STAGE_SERVER_PRELOAD，`SandboxCommon::LoadAppSandboxConfigCJson`）：读 `etc/sandbox` 目录策略下 `appdata-sandbox.json` + `appdata-sandbox-isolated.json`（构建期已把 64 位/asan 附加配置合入主文件，`etc/BUILD.gn:20-33` + `etc/sandbox/appdata_sandbox_fixer.py`）。挂载执行（STAGE_CHILD_EXECUTE @ HOOK_PRIO_SANDBOX，`SetAppSandboxProperty`，`modules/sandbox/normal/appspawn_sandbox_manager.cpp:26-63`）：APP_FLAGS_NO_SANDBOX 跳过 → CLONE_NEWPID 时先 getprocpid → `EnableSandboxNamespace(appProperty, sandboxNsFlags)`（unshare CLONE_NEWNS；网络隔离附 CLONE_NEWNET + `EnableNewNetNamespace` 写 `/sys/devices/virtual/net/lo/flags` 置 IFF_LOOPBACK）→ 分层挂载：`SetCommonAppSandboxProperty`（common 段：app-base/app-resources/app-nocheck 子段）→ `SetPrivateAppSandboxProperty`（individual 按包名）→ `SetPermissionAppSandboxProperty`/`SetInvertedPermissionAppSandboxProperty`（permission 段按 `ohos.permission.*` 键授权 gids/dec-paths 挂载）→ overlay/资源/HSP/IPC 组段 → `DoAllSymlinkPointslink` → `ChangeCurrentDir` 切根（沙箱根 `/mnt/sandbox/<currentUserId>/<PackageName>`）。占位符替换：`<currentUserId>/<permissionUserId>/<permissionUser>/<PackageName>/<PackageName_index>/<variablePackageName>/<preunlock>/<clonePackageName>/<installPackageName>/<arkWebPackageName>/<hostUserId>/<devModel>`（sandbox_def.h:121-132，可经 `AddVariableReplaceHandler` 扩展）。DEC 下发：`SetDecWithDir/SetDecPolicyWithPermission/SetDecDenyWithDir/SetDecReadOnlyPolicyWithPermission`（SandboxCore 静态方法，`modules/sandbox/normal/sandbox_core.cpp`；`sandbox_dec.c` 只含全局策略函数）：构造 `IoctlDecPolicyBatch{tokenId,timestamp,path[8],pathNum,userId,flag}` 经 `/dev/dec` ioctl（命令 HM_SET_POLICY_ID/DEL/QUERY/CHECK/DESTORY/CONSTRAINT/DENY/SET_PREFIX/ADD_PATH_MARK/SET_IGNORE_CASE，base 's'）批量下发（每批 ≤8 条） |
| 关键流程 | debug HAP：STAGE_PARENT_PRE_FORK `InstallDebugSandbox`（根 `/mnt/debugtmp/<currentUserId>/debug_hap/<variablePackageName>`）/ MSG_UNINSTALL_DEBUG_HAP 时 `UninstallDebugSandbox`；分身应用：`LoadCloneAppGrantDownloadConfig`（`etc/clone_app/clone_app_download_folder.json`）+ EXT_DATA_CLONE_APP_GRANT；共享目录：`SpawnMountDirToShared`（PRE_FORK）动态目录挂共享；锁屏：STAGE_SERVER_LOCK（见解锁机制）；失败统计 SPAWN_MOUNT_FULL/SPAWN_MOUNT_COUNT 事件 |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 配置即接口：根目录 `appdata-sandbox*.json`（安装 `/etc/sandbox`）；扩展段 `RegisterExpandSandboxCfgHandler(name,prio,handle)`；独立查询 `interfaces/innerkits/dec_util`（`GetDecPathMap` 供 sandbox_manager_service 清理、`GetIgnoreCaseDirs`） |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `SandboxCore`（全静态，`modules/sandbox/normal/sandbox_core.h`）；段名常量集（sandbox_def.h:62-74） |
| 核心成员 | `g_sandboxRootPathTemplate="/mnt/sandbox/<currentUserId>/<PackageName>"`；`SANDBOX_MODE_READ=0x1/WRITE=0x2`、`DEC_MODE_DENY_INHERIT=1<<9` |
| 核心方法 | `LoadAppSandboxConfigCJson/SetAppSandboxProperty/DoAllMntPointsMount/DoAllMntPointsMountNocheck/DoAllSymlinkPointslink/DoSandboxRootFolderCreate/DoAllCreateOnlyOnDemand/SetCommonAppSandboxProperty/SetPrivateAppSandboxProperty/SetPermissionAppSandboxProperty/SetOverlayAppSandboxProperty/MountAllHsp/MountAllGroup/MountIPCGroup/ChangeCurrentDir/EnableSandboxNamespace/SetAppSandboxPropertyNweb/InstallDebugSandbox`（`modules/sandbox/normal/`）；SetDecWithDir/SetDecPolicyWithPermission/SetDecReadOnlyPolicyWithPermission/SetDecDenyWithDir（SandboxCore 静态方法，`modules/sandbox/normal/sandbox_core.cpp:1575-1702`；`sandbox_dec.c` 只含全局策略函数 SetDecPolicyInfos/SetDecPolicy/DestroyDecPolicyInfos） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | 挂载发生在子进程（fork 后）执行，不影响服务端 namespace；nweb 渲染沙箱根固定 `/mnt/sandbox/com.ohos.render/` |
| 并发约束 | 配置树全程只读；debug 沙箱安装发生在父进程 PRE_FORK（需 root 能力在父侧保留） |
| 安全约束 | `appdata-sandbox*.json` 是应用隔离边界（AGENTS 列为不可随意改动项）；permission 段的 gids/dec-paths 即目录授权，新增需权限评审；`modules/modern/` 为未接线实验代码，禁止当作现行实现引用 |

## 子进程属性设置链（uid/gid/caps/seccomp/selinux/xpm）

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 应用进程身份切换（root→应用 uid）过程中 capabilities、seccomp、SELinux 域、代码签名属性必须按依赖顺序设置，任何错序都会造成能力丢失或越权窗口 |
| 技术目标 | 在 exec 前把子进程从"root 孵化器"安全收敛为"目标应用形态"，一步到位无中间可利用态 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 主链 `SpawnSetProperties`（STAGE_CHILD_EXECUTE @ HOOK_PRIO_PROPERTY，`modules/common/appspawn_common.c:821-864`）固定顺序：`SpawnLoadSilk` → `umask(0002)` → `SetKeepCapabilities`（uid≠0 时 `prctl(PR_SET_KEEPCAPS,1)`，:148-164）→ `SetXpmConfig`（CODE_SIGNATURE_ENABLE：`/dev/xpm` + `InitXpmWithParam`（provision/sign/distribution/API target version/idType）；nweb 走 `SetNWebXpmConfig`（ioctl XPM_SET_JITFORT_ENABLE），:399-468）→ `SetProcessName`（prctl 短名 ≤15 + longProcName，:115-146）→ `SetSchedPriority`（appspawn/hybrid：SCHED_FIFO|SCHED_RESET_ON_FORK prio1 + `/dev/qos_sched_ctrl` QoS，:609-658）→ `SetUidGid`（:534-595：`setgroups(gidTable)` → `setresgid` → **`SetSeccompFilter`** → `setresuid`；校验 uid/gid ≥`MIN_VALID_APP_UID/GID=10000`；扩展 TLV "uid"（UserId）时 `SetUserId`；HAP_DEBUGGABLE+开发者模式 `prctl(PR_SET_DUMPABLE,1)`）→ `SetAppAgentId` → `SetFileDescriptors`（stdin/out/err → /dev/null，:660-691）→ `SetCapabilities`（capset 三集；GRAPHIC_PERMISSION_CHECK 下按 `g_permissionAttrMap` 权限映射（`ohos.permission.kernel.NET_RAW`→CAP_NET_RAW 等）；NoShareFs 时 `SetAmbientCapabilities`（CAP_DAC_OVERRIDE/CAP_FOWNER），:166-312）→ `SetSelinuxCon`（`modules/common/appspawn_adapter.cpp:135-159`，HapContext.HapDomainSetcontext；native 进程要求开发者模式）→（native）`InitSecCompClientEnhance`。前置 STAGE_CHILD_PRE_COLDBOOT 链（HOOK_PRIO_HIGHEST 顺序）：`SpawnInitSpawningEnv`（SetProcessName、`ClearEnvironment`（解阻塞 SIGCHLD/SIGTERM、关 forkCtx 读端）、`ResetParamSecurityLabel`、`SetAppAccessToken`（`SetSelfTokenID`；nweb/isolated 用 TokenIdKit.GetRenderTokenID）、`SpawnSetPreInstalledFlag`，:758-774）→ `SetFdEnv`（AppFd 的 fd 写环境变量 `APPSPAWN_FD_<name>`，:932-972）→ `SpawnSetAppEnv`（AppEnv 扩展 JSON → setenv + `InitAppCommonEnv` 设 USER=uid）。注意：`RecordStartTime` 不属于 PRE_COLDBOOT 链，它注册于 STAGE_CHILD_PRE_RUN（`appspawn_common.c:1010`），是孵化完成后的收尾 hook |
| 关键流程 | 其余 STAGE_CHILD_EXECUTE 参与者：`SpawnEnableCache`（libc mallopt M_TCACHE_PERFORMANCE_MODE + `SetInternetPermission`）、`SetAppSandboxProperty`（沙箱）、`SpawnSetEncapsPermissions`（/dev/encaps ioctl 进程类型/权限/标志，magic 'E'）、`AsanSpawnInitSpawningEnv`（LD_PRELOAD/ASAN_OPTIONS 等）；STAGE_CHILD_POST_RELY：`SpawnComplete`（InitDebugParams dlopen libhidebug.so） |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 输入即消息 TLV（DAC_INFO 的 uid/gid/gidTable、ACCESS_TOKEN_INFO 的 accessTokenIdEx、DOMAIN_INFO 的 apl、PERMISSION 位图、AppSignType/XpmIdType 扩展 TLV）；编译开关 `appspawn_support_code_signature`、`appspawn_enable_spm` |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppDacInfo{uid,gid,gidCount,gidTable[64],userName[64]}`（appspawn.h:64-70） |
| 核心成员 | `g_permissionAttrMap`（权限→cap 映射表）；`MIN_VALID_APP_UID/GID` |
| 核心方法 | `SpawnSetProperties/SetKeepCapabilities/SetUidGid/SetCapabilities/SetXpmConfig/SetNWebXpmConfig/SetProcessName/SetSchedPriority/SetSelinuxCon/SetInternetPermission/SetFdEnv/SpawnSetAppEnv/SpawnInitSpawningEnv/SpawnEnableCache/SpawnSetEncapsPermissions`（`modules/common/appspawn_common.c`、`appspawn_adapter.cpp`、`appspawn_encaps.c`） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | seccomp filter 文件在 PRELOAD 阶段预打开（`PreLoadSetSeccompFilter`）；无 selinux 配置时 SetSelinuxCon 降级告警（native 要求开发者模式） |
| 并发约束 | 全链在子进程 fork 后执行，与父进程无共享可变状态 |
| 安全约束 | 顺序（KEEPCAPS→...→setgroups→setresgid→seccomp→setresuid→caps→selinux）不可调整；uid 下限校验不可移除；dumpable 只在 debuggable+开发者模式开 |

## SPM 权限重建与引用计数

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 客户端消息理论上可伪造 uid/tokenId（AbilityManagerService 被攻破场景）；内核侧 tokenid/uid 引用计数需要与孵化/退出严格对称，否则计数泄漏导致 uid 永久占满 |
| 技术目标 | 以内核 SPM 数据为可信源重建权限 TLV，并保证"增加-递减"与孵化成败/应用退出完全配对 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 模块 `modules/spm/`（lib `libappspawn_spm.so`，装 `lib*/appspawn/common`，define `APPSPAWN_ENABLE_SPM`，依赖 `access_token:libpermsetproc_shared`）。注册（spm.c:1338-1345）：STAGE_SERVER_PRELOAD @COMMON → `SpmPreloadHook`（按 RunMode 初始化 `g_spawnId`（SPAWN_ID_APP=1/NWEB=2/NATIVE=3/CJAPP=4/HYBRID=5）+ `SpmClearSpawnidRefCnt` 清陈旧计数）；STAGE_PARENT_MSG_DECODE @HIGHEST → `OnMessageRebuildFromSPM`；STAGE_SERVER_SPAWN_ABORT @HIGHEST → `OnSpawnAbortUpdateRefCount`；STAGE_SERVER_APP_CLEANUP @HIGHEST → `OnAppExitUpdateRefCount`。重建流程 `RebuildMessageFromSPM`（:1143-1188）：`GetTokenidAndUidFromMsg` → `IncreaseRefCounts`（置 ctx.spmRefAdded 位图：SPM_REF_TOKENID 0x01/SPM_REF_UID 0x02）→ `GetAndValidateSpmData`（内核 `SpmGetEntry` 取数据，校验 tokenidattr/uid；TOKENID_ATTR_MISMATCH(-3)/INVALID_DATA(-4) 即安全中止）→ `ValidateUidRefCount`（nweb/isolated）→ `BuildAndReplaceMessage`（两阶段：`CollectTlvsInOrder` 收集 TLV 描述符链表 → `WriteTlvsToBuffer` 精确分配重写；失败回退原消息）。递减：按位图调 `SpmDecTokenidRefCnt(tokenid&0xFFFFFFFF, spawnId)`/`SpmDecUidRefCnt(uid, spawnId)`，成功才清位（防双重释放）。Linux 平台（`content.isLinux`）整体跳过（无 SPM 内核态） |
| 关键流程 | 错误码 `SpmErrorCode`（0 成功；-1 INVALID_PARAM、-2 NO_MEMORY、-3 TOKENID_ATTR_MISMATCH、-4 INVALID_DATA、-5 REF_COUNT_LIMIT、-6 REF_COUNT_INC_FAILED、-7 GET_SPM_FAILED、-8 TLV_BUILD_FAILED、-9 MSG_REBUILD_FAILED、-10 UID_MISMATCH、-11 MISSING_MSG_DATA、-12 SPM_NOSUPP）；APL 等级 `AplLevel{NORMAL=1,SYSTEM_BASIC=2,SYSTEM_CORE=3}`；distribution type 映射 8 种（none/app_gallery/enterprise/os_integration/crowdtesting/enterprise_normal/enterprise_mdm/internaltesting） |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 无独立对外 API（全 hook 内化）；开关 `appspawn_enable_spm`；相关扩展 TLV："ProvisionType"、"AppSignType"、"AppDistributionType"、"XpmIdType"、"uid" |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `RebuildTlvEntry`（两阶段构建器节点，`modules/spm/tlv_builder.h`）；`AplLevel`/`SpmErrorCode`（spm.h） |
| 核心成员 | `AppSpawningCtx.spmRefAdded`/`AppSpawnedProcess.spmRefAdded`；`MAX_KERNEL_PERMISSIONS=256/MAX_PERM_SIZE=8192` 等容量常量 |
| 核心方法 | `RebuildMessageFromSPM/OnMessageRebuildFromSPM/OnSpawnAbortUpdateRefCount/OnAppExitUpdateRefCount/SpmPreloadHook/RunModeToSpawnId/GetSpawnId/IncreaseRefCounts/GetAndValidateSpmData`（`modules/spm/spm.c`）；`CreateTlvEntry/AddStandardTlv/AddExtTlv/WriteTlvEntriesToBuffer`（`modules/spm/tlv_builder.c`）；`GetPermissionNodeByOpcode/GetSpawnFlagIndexesFromPermissionBitmap`（`modules/spm/spm_permission.c`） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | 依赖内核 SPM 与 access_token 接口；Linux 主机（isLinux）路径全部跳过 |
| 并发约束 | 位图状态随上下文流转（AppSpawningCtx→AppSpawnedProcess），单线程内闭环 |
| 安全约束 | 安全错误（-3/-4）必须中止孵化；abort 路径递减循环后整体清零、app-exit 路径逐位成功后清（防二次递减）；重建失败回退原消息时不得放宽校验 |

## 解锁挂载三级机制（unlock mount 一级/二级/三级）

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 锁屏期间应用目录策略收紧后，解锁时需要对一批应用恢复挂载/授权，且该动作不能长时间阻塞孵化主循环 |
| 技术目标 | 按负载分级执行解锁：优先复用 prefork 预留进程，其次临时 fork，最重时主进程串行，全程限时 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 输入 MSG_LOCK_STATUS（扩展信息 `<userId>:<0|1>`，userId 限 100~10736）：`ProcessAppSpawnLockStatusMsg`（`standard/appspawn_service.c:2352-2395`）设参数 `startup.appspawn.lockstatus_<uid>`；解锁走 `HandleUnlockEvent`（:2609-2651）分级：一级 `TryLevel1PreforkUnlock`（:2561-2607，复用 prefork 预留进程执行解锁 fork）、二级 `ForkAndDoUnlockMount`（:2680-2729，临时 fork 进程）、三级 `DoUnlockMountSerial`（:2731-2742，主进程串行兜底）。核心动作 `ProcessUnlockMessage`（:2744-2777）：临时提升 SCHED_FIFO → STAGE_SERVER_LOCK（sandbox 模块 `HandleUnlockMountForUser`、`UpdateDataGroupDirs`，配合 `sandbox_unlock_mount.cpp`）→ 恢复调度。超时 `UNLOCK_MOUNT_TIMEOUT_MS=30000`；完成上报 UNLOCK_MOUNT_ALL_DONE / 失败 UNLOCK_MOUNT_APP_FAIL（含一级/二级成败与 UNLOCK_MOUNT_REFORK 等关键事件） |
| 关键流程 | prefork 子进程侧解锁指令经 pipe MSG_LOCK_STATUS 分支 `HandlePreforkUnlockMsg` |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 客户端 `AppSpawnClientSendUserLockStatus(userId,isLocked,timeoutSec)`（storage_manager 调用）；观测 `hisysevent.yaml` 的 UNLOCK_MOUNT_* 事件 |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnUnlockMsg{uid,reserved[2]}`（common/appspawn_server.h） |
| 核心成员 | `UNLOCK_MOUNT_TIMEOUT_MS`；`content->currentUnlockUid` |
| 核心方法 | `ProcessAppSpawnLockStatusMsg/HandleUnlockEvent/TryLevel1PreforkUnlock/ForkAndDoUnlockMount/DoUnlockMountSerial/ProcessUnlockMessage/HandlePreforkUnlockMsg`（appspawn_service.c）；`HandleUnlockMountForUser/UpdateDataGroupDirs`（`modules/sandbox/normal/sandbox_unlock_mount.cpp`、`sandbox_shared_mount.cpp`） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | 一级依赖 prefork 可用；三级会占用主循环（串行） |
| 并发约束 | 解锁期间孵化请求继续排队（单线程）；调度提升只在动作窗口内 |
| 安全约束 | userId 范围校验防越权；解锁动作限定 STAGE_SERVER_LOCK hook 面 |

## 进程死亡处理与可观测性（通知/kill reason/事件）

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | AbilityManagerService 需要即时感知应用死亡（驱动 ability 生命周期）；稳定性分析需要死亡原因与孵化耗时数据 |
| 技术目标 | 死亡信号单点收敛（signalfd），原因经 JSON 管道与内核双通道上报，性能/失败数据持续统计 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 死亡链：signalfd SIGCHLD（`ProcessSignal`，`standard/appspawn_service.c:226-254`）→ `waitpid(-1,WNOHANG)` 循环 → `HandleDiedPid`（:195-224）：reservedPid 分支清理 → `GetSpawnedProcess` → `SetKillReasonFromStatus`（REASON_SIGNAL_KILL/REASON_SIGNAL_EXIT，:180-193）→ `WriteSignalInfoToFd`（:148-175，向 `content->signalFd` 写 JSON `{pid,uid,signal,bundleName}`——即客户端经 MSG_OBSERVE_PROCESS_SIGNAL_STATUS + `AppSpawnReqMsgAddFd("SpawnListenFd",fd)` 注册的管道）→ STAGE_SERVER_APP_DIED（`modules/sysevent/event_reporter.cpp` 上报 PROCESS_EXIT：PROCESS_NAME/PID/UID/STATUS）→ STAGE_SERVER_APP_CLEANUP（SPM 减引用；`KillReasonReportHook`（`modules/common/appspawn_kill_reason.c`）经 `/dev/sysload` ioctl SET_KILL_INFO 上报内核）→ `TerminateSpawnedProcess`（nweb 进 diedQueue ≤5，供 MSG_GET_RENDER_TERMINATION_STATUS 查询）。性能统计：`modules/sysevent/hisysevent_adapter.cpp`——孵化耗时超阈值上报 SPAWN_PROCESS_DURATION（200ms；冷启动 5s）与 SPAWN_ABNORMAL_DURATION（20ms 函数级）；挂载计数 SPAWN_MOUNT_COUNT/SPAWN_MOUNT_FULL；24h 定时器 `InitHisyseeventTimer` 聚合统计。失败上报：SPAWN_CHILD_PROCESS_FAIL（FAULT，含 SRC/TARGET_PATH）；孵化中连续 5 次崩溃上报 APPSPAWN_MAX_FAILURES_EXCEEDED 并自重启。停止：SIGTERM → `StopAppSpawn`（kill 全部 spawned + `LE_StopLoop`）；cgroup 模块监听 `startup.device.ctl` 与优雅停止参数 `startup.appspawn.graceful_stop.<uid>` 联动停机 |
| 关键流程 | HiTrace：`StartAppspawnTrace/FinishAppspawnTrace`（HITRACE_TAG_APP，`common/appspawn_trace.cpp`）标记孵化区间；MSG_DUMP 触发进程内 dump（DumpAppSpawnMsg/AppSpawnDump） |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | 客户端 `SpawnListenFdSet/SpawnListenCloseSet`（及 Native/Hybrid 变体）注册监听；观测面：hisysevent 域 APPSPAWN 8 事件 + STARTUP.PROCESS_EXIT；hitrace 查看孵化区间 |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | `AppSpawnedProcess`（台账）；hisysevent 事件名宏（`modules/sysevent/hisysevent_adapter.h:90-117`） |
| 核心成员 | 阈值 `SPAWN_DURATION=200ms/SPAWN_COLDRUN_DURATION=5s/FUNC_REPORT_DURATION=20ms/DURATION_TIMER_TIMEOUT=24h`；`MAX_DIED_PROCESS_COUNT=5` |
| 核心方法 | `ProcessSignal/HandleDiedPid/SetKillReasonFromStatus/WriteSignalInfoToFd/StopAppSpawn/ProcessTerminationStatusMsg`（`standard/appspawn_service.c`、`appspawn_appmgr.c`）；`ReportSpawnChildProcessFail/ReportMountFail/ReportKeyEvent/ReportAbnormalDuration/AddStatisticEventInfo/AppSpawnHiSysEventWrite`（`modules/sysevent/hisysevent_adapter.cpp`）；`KillReasonReportHook`（`modules/common/appspawn_kill_reason.c`） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | diedQueue 仅 nweb 且 ≤5 条（旧记录淘汰）；kill reason 依赖 `/dev/sysload` 驱动 |
| 并发约束 | waitpid 循环在单线程内一次清空；JSON 写管道非阻塞 |
| 安全约束 | 通知管道 fd 由内核 SCM_RIGHTS 传递，仅注册方可收；PROCESS_EXIT 含 uid/pid 属设备标识类数据，遵循 hisysevent 隐私规范 |

## 多变体单源码机制（define + -mode 模板）

### 解决的问题（Problem）
| 子维度 | 内容 |
|---|---|
| 业务痛点 | 5 类进程（应用/渲染/native/仓杰/混合）孵化逻辑高度同构但入口、socket、模块集不同，维护 N 份代码必然漂移 |
| 技术目标 | 一份源码产出全部变体：编译期用 define 裁差异，运行期用 `-mode` 选行为模板 |

### 原理（Principles）
| 子维度 | 内容 |
|---|---|
| 核心机制 | 编译（`standard/BUILD.gn`）：5 个 target 共享同一组源文件（appspawn_server.c/appspawn_appmgr.c/appspawn_fd_manager.c/appspawn_kickdog.c/appspawn_main.c/appspawn_msgmgr.c/appspawn_service.c + appspawn_trace.cpp + modules/modulemgr/appspawn_modulemgr.c），仅 define 不同：appspawn（无宏，含 APPSPAWN_SUPPORT_PREFORK/HISYSEVENT/CODE_SIGNATURE/WITH_SELINUX）、nwebspawn（NWEB_SPAWN）、nativespawn（NATIVE_SPAWN）、cjappspawn（CJAPP_SPAWN）、hybridspawn（HYBRID_SPAWN）；全部启用 CFI 与 pac_ret，导出面经 `libappspawn_stub_versionscript` 限定；另有 `appspawn_helper`（APPSPAWN_HELPER 共享库）与 `pid_ns_init`。运行期（`standard/appspawn_main.c:31-45`）：`g_appSpawnStartArgTemplate`（CJAPP 用 `g_appCJSpawnStartArgTemplate`）把 serverName 映射为 `{mode, moduleType, socketName, serverName, initArg}`（如 "app_cold"→MODE_FOR_APP_COLD_RUN/冷启动 initArg=0 需 argc≥10）；`main`（:101-165）取 `argv[MODE_VALUE_INDEX=2]` 查表（`GetAppSpawnStartArg`），编译宏决定默认项 |
| 关键流程 | 各变体 init 配置：appspawn.cfg（boot 拉起、critical [1,4,240]）、nwebspawn.cfg（条件启动：bootevent.boot.completed / web 引擎安装后 reset）、nativespawn.cfg/cjappspawn.cfg（ondemand，`-mode appspawn`）、hybridspawn.cfg（ondemand：`persist.appspawn.hybridspawn.enable=true` 且 `persist.appspawn.hybridspawn.unified=false` 时启动，stop 条件为 `enable=false`；`unified` 仅被 ace_adapter 用于预载语言选择，不门控 cfg）、appspawndf.cfg（DF 变体：复用 appspawn 二进制 + LD_PRELOAD libdfmalloc2，socket AppSpawndf，客户端 `AppSpawnClientSendMsgDfControl` 白名单分流） |

### 使用方式（Usage）
| 子维度 | 内容 |
|---|---|
| 核心 API | `-mode` argv 契约（serverName 列表即模板键）；冷启动 argv 布局 `-fd <fd> <flags> <msgSize> -param <processName> <clientId>`（索引常量在 `standard/appspawn_manager.h:39-48`）；构建入口 `//base/startup/appspawn:appspawn_all`，产品经 `appspawn.gni` 开关组合 |

### 代码关联（Code）
| 子维度 | 内容 |
|---|---|
| 核心类 | 启动参数表结构（appspawn_main.c 内） |
| 核心成员 | `RunMode`/`RunProcess`/`CJRunProcess` 枚举（common/appspawn_server.h:33-64） |
| 核心方法 | `main/GetAppSpawnStartArg/CheckPreload`（`standard/appspawn_main.c`）；模块目录映射 `AppSpawnLoadAutoRunModules`（`modules/modulemgr/appspawn_modulemgr.c:29-40`） |

### 约束与限制（Constraints）
| 子维度 | 内容 |
|---|---|
| 系统限制 | 变体专属能力（nweb clone、prefork、hisysevent、DF）以编译宏包裹；`-mode` 契约与 cfg 中的 argv 字符串强耦合 |
| 并发约束 | 不适用 |
| 安全约束 | 共享代码改动须在 5 个 define 变体下分别确认正确（AGENTS 架构不变量）；nativespawn/cjappspawn cfg 复用 `-mode appspawn` 的事实易被误改为独立模式 |
