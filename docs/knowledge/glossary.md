# 术语表

## appspawn（应用孵化器）
startup 子系统部件（`bundle.json` name `@ohos/appspawn`），标准系统二进制 `appspawn`（ArkTS/JS 应用）、由 init 按 `appspawn.cfg` 拉起（socket `AppSpawn` 由 init 预建）。广义也指本仓 5 个变体的统称。区别于 init：init 孵化系统服务，appspawn 孵化应用域进程。

## 五变体（appspawn/nwebspawn/nativespawn/cjappspawn/hybridspawn）
同一组源码、靠编译宏区分的 5 个可执行（`standard/BUILD.gn`）：`appspawn`（无宏，ArkTS 应用）、`nwebspawn`（NWEB_SPAWN，ArkWeb 渲染/GPU 进程）、`nativespawn`（NATIVE_SPAWN，native 进程，ondemand）、`cjappspawn`（CJAPP_SPAWN，仓杰应用）、`hybridspawn`（HYBRID_SPAWN，混合应用）。运行期可再经 `-mode` argv 切换（含 `*_cold` 冷启动模板，`standard/appspawn_main.c` `g_appSpawnStartArgTemplate`）。区别于 appspawndf：DF 内存优化形态独立服务名但复用 `appspawn` 二进制（`-mode appspawn` + LD_PRELOAD libdfmalloc2）。

## 冷启动（cold run / cold start）
以"已提前 exec 的专用进程"直接执行孵化请求：请求方发 `AppSpawnClient` 带 `APP_COLD_START` 标志，服务端把消息写入共享内存（`/data/service/el1/startup/<spawnName>/...`）后 `execv` 自身（`-mode <spawn>_cold -fd <fd> ...`），新进程从 argv+mmap 还原消息并完成孵化（`AppSpawnColdRun`，`standard/appspawn_service.c:1917-1950`）。区别于 prefork：cold run 是"提前 exec"，prefork 是"提前 fork"。

## prefork（预留进程 / apppool）
启动后预创建的空闲子进程（进程名 `apppool`，宏 `PREFORK_PROCESS`，`standard/appspawn_service.c:56`），孵化时直接把请求消息写入 mmap 共享内存、经 pipe 通知预留进程 fork 出应用——省去 appspawn 主进程的 fork 成本。是"单保留"而非进程池：每消费一个立即补建（`ProcessPreFork`）。启用条件：编译宏 + `persist.sys.prefork.enable` + MODE_FOR_APP_SPAWN + 非冷启动 + `bootevent.boot.completed`。旧文档写 "PreforkProcess" 是进程名勘误，实际 prctl 名为 "apppool"。

## TLV（Type-Length-Value）
appspawn IPC 消息编码：头部 `AppSpawnMsg`（magic=0xEF201234、msgType、msgLen、msgId、tlvCount、processName[256]）+ 若干 TLV 块。标准 TLV（`AppSpawnTlv`：tlvLen+tlvType）按类型直接索引；扩展 TLV（`AppSpawnTlvExt`：+dataLen/dataType/tlvName[32]）按名（如 "AppEnv"、"render-cmd"）追加。整消息上限 64KB。编解码：服务端 `standard/appspawn_msgmgr.c`、客户端 `interfaces/innerkits/client/appspawn_msg.c`、SPM 重建 `modules/spm/tlv_builder.c`。

## Hook 阶段（STAGE_*）
孵化流水线的确定性扩展点（`modules/module_engine/include/appspawn_hook.h:57-84`）：服务端期（SERVER_PRELOAD/LOCK/ARKWEB_PRELOAD/ARKWEB_UNLOAD/EXIT/APP_ADD/APP_CLEANUP/APP_DIED/SPAWN_ABORT）、父进程期（PARENT_PRE_FORK/POST_FORK/PRE_RELY/POST_RELY/MSG_DECODE/UNINSTALL/BOOT_IMG）、子进程期（CHILD_PRE_COLDBOOT/EXECUTE/PRE_RELY/POST_RELY/PRE_RUN）。与优先级（HOOK_PRIO_HIGHEST=1000...LOWEST=5000）共同决定 hook 执行序，属模块 ABI。

## 模块（module / MODULE_CONSTRUCTOR）
功能 `.so`（安装 `lib*/appspawn/<type>`），加载时经 `MODULE_CONSTRUCTOR(void)`（`__attribute__((constructor))` 封装）自注册 hook。现有：common、sandbox、spm、ace_adapter、nweb_adapter、native_adapter、asan、sysevent 等（`modules/`）。模块可调引擎符号受 `libappspawn.stub.json` 限定。注意 `modules/modern/` 是未接线的实验代码（无 BUILD.gn 引用）。

## SPM（Security Process Manager）
内核权限子系统（access_token 侧接口 `SpmGetEntry/SpmInc/DecTokenidRefCnt/SpmInc/DecUidRefCnt` 等，经 `libpermsetproc_shared`）：维护 tokenid/uid 引用计数并持有内核权限数据。appspawn 在 STAGE_PARENT_MSG_DECODE 以内核数据重建权限 TLV（防消息伪造），并在 SPAWN_ABORT/APP_CLEANUP 时对称递减计数（`modules/spm/spm.c`）。区别于"设置 uid/gid"：实际 setresuid 在 `modules/common` 执行。

## APL（Ability Privilege Level）
应用权限等级（`modules/spm/spm.h` `AplLevel`）：NORMAL/SYSTEM_BASIC/SYSTEM_CORE。随消息 TLV_DOMAIN_INFO（hapFlags+apl 字符串）传入，参与 selinux 域与 DEC 判定。

## DEC（Dynamic Enhance Control）
内核路径访问策略设备 `/dev/dec`（ioctl base `'s'`）：按 tokenId+路径对目录配置读写/拒绝策略，支持 deny 继承（`DEC_MODE_DENY_INHERIT`）与只读策略。appspawn 沙箱挂载时按 permission 段的 `dec-paths/dec-readonly-paths` 下发（`modules/sandbox/sandbox_dec.c`，批量每 ioctl ≤8 条）；独立查询接口 `interfaces/innerkits/dec_util/include/dec_api.h`（`GetDecPathMap`/`GetIgnoreCaseDirs`）。**不是 fscrypt**（仓内无任何 fscrypt 调用）。

## 应用沙箱（appdata-sandbox）
每个应用独立的 mount namespace + 挂载集合，根模板 `/mnt/sandbox/<currentUserId>/<PackageName>`（`modules/sandbox/normal/sandbox_def.h:80`）。配置 `appdata-sandbox.json` 顶层五段：`common`（app-base/app-resources/app-nocheck 子段）、`individual`（按包名）、`permission`（约 40 个 `ohos.permission.*` 键，按 gids/dec-paths 授权挂载）、`debug`、`create-only-on-demand`。占位符如 `<currentUserId>`、`<PackageName>`、`<variablePackageName>` 等十余种。区别于 init 的 system/chipset 沙箱（服务域收敛）。

## isolated 进程（隔离进程）
独立沙箱配置的应用形态：使用 `appdata-sandbox-isolated.json`（`APP_ISOLATED_JSON_CONFIG`，独立安装）。渲染进程（nweb）用 `__internal__.com.ohos.render`/`__internal__.com.ohos.gpu` 的 individual 段，根在 `/mnt/sandbox/com.ohos.render/`。

## 解锁挂载（unlock mount，一级/二级/三级）
锁屏态应用目录按需解挂/解锁的三级机制（`standard/appspawn_service.c:2561-2777`）：一级复用 prefork 预留进程（TryLevel1PreforkUnlock）、二级临时 fork（ForkAndDoUnlockMount）、三级主进程串行（DoUnlockMountSerial），核心动作 STAGE_SERVER_LOCK（sandbox 模块的 UpdateDataGroupDirs/HandleUnlockMountForUser），超时 30 秒，完成上报 UNLOCK_MOUNT_ALL_DONE。

## SpawnListenFd（进程退出监听）
客户端（AbilityManagerService）预先经 `AppSpawnReqMsgAddFd("SpawnListenFd", fd)` 传入管道 fd 的死亡通知机制：子进程退出时服务端向该 fd 写 JSON `{pid,uid,signal,bundleName}`（`WriteSignalInfoToFd`），替代轮询。对应消息 MSG_OBSERVE_PROCESS_SIGNAL_STATUS。

## kill reason（死亡原因上报）
应用退出的内核侧记录：经 `/dev/sysload` ioctl SET_KILL_INFO 上报（`modules/common/appspawn_kill_reason.c`），配合 `SetKillReasonFromStatus`（REASON_SIGNAL_KILL/REASON_SIGNAL_EXIT）。

## devicedebug（设备调试）
开发者调试通道 MSG_DEVICE_DEBUG（扩展信息 "devicedebug" JSON `{app,op,args}`）：shell 经 `devicedebug` CLI（`service/devicedebug/`）对可调试（isDebuggable）应用执行 kill 等操作，错误码 APPSPAWN_DEVICEDEBUG_ERROR_APP_NOT_EXIST/_NOT_DEBUGGABLE。

## begetctl boot（begetctl 调试启动）
MSG_BEGET_CMD + 客户端标志 `APP_BEGETCTL_BOOT`（`util/include/appspawn_utils.h:66`，0x400，begetctl 路径实际判定的常量；注意 `appspawn.h` 的 flags 枚举另有 `APP_FLAGS_BEGETCTL_BOOT`=0x40000，两者不同）：开发者模式下经 begetctl 直接孵化调试应用，子进程 exec /bin/sh 接管 pty（`modules/common/appspawn_begetctl.c`，STAGE_CHILD_PRE_RUN @ LOWEST）。

## checkpoint（镜像/工作进程）
启动加速的场景化孵化：MSG_SPAWN_IMAGE_PROCESS / MSG_SPAWN_WORKER_PROCESS → STAGE_PARENT_BOOT_IMG hook（`modules/ace_adapter/appspawn_checkpoint.c`），响应携带 checkPointId 与镜像 pid；AppSpawnCheckpointInfo TLV（imgPid/checkPointId/imgName[256]）。

## HNP（Harmony Native Package）
原生包机制（inner-kit `interfaces/innerkits/hnp:hnpapi`；服务 `service/hnp/`：hnp 安装/卸载 CLI 与 installer）。允许预置/安装原生程序并在受控环境执行。

## encaps
内核进程类型/权限框架：服务端经 `/dev/encaps` ioctl（magic 'E'，SET_ENCAPS_PROC_TYPE_CMD 等）为子进程设置类型与权限标志（`modules/common/appspawn_encaps.c`）。init 侧对应服务 cfg `kernel_permission` 字段（另一仓机制）。

## XPM（代码签名/执行权限管理）
`/dev/xpm` 设备：孵化时按 provision/sign/distribution/API target version 等下发执行属性（`SetXpmConfig`，`modules/common/appspawn_common.c:399-468`；nweb 走 `SetNWebXpmConfig` 含 XPM_SET_JITFORT_ENABLE）。依赖 `appspawn_support_code_signature` 与 code_signature 子系统。

## appspawndf（DF 变体）
DF 内存优化形态：独立服务 `appspawndf`（`appspawndf.cfg`，socket `AppSpawndf`，LD_PRELOAD=libdfmalloc2.z.so），客户端按 DF 白名单分流（`AppSpawnClientSendMsgDfControl`，`interfaces/innerkits/client/appspawn_client.c:485-518`）。

## lockstatus（用户锁状态消息）
MSG_LOCK_STATUS：storage_manager 等通知用户锁定/解锁（扩展信息 `<userId>:<0|1>`），服务端写参数 `startup.appspawn.lockstatus_<uid>` 并驱动解锁挂载三级流程（一级/二级/三级）。区别于 `startup.appspawn.graceful_stop.<uid>`（cgroup 优雅停止参数）。

## lite 版（小型系统 appspawn）
`lite/` 路径：samgr_lite 服务（服务名 "appspawn"，SYSEX_SERVICE_INIT）、JSON 消息（bundleName 7-127 字节/identityID 1-24 字节/capability ≤10）、直接 fork + SetUidGid/SetCapabilities，入口 `AbilityMain(identityID)`；无 TLV/hook 引擎/沙箱/SPM/prefork。主循环 `while(1) pause()` + sigaction SIGCHLD 回收。

## 错误码打包（DECLARE_APPSPAWN_ERRORCODE）
本仓错误码格式（`util/include/appspawn_error.h`）：`39<<21`（子系统 startup，bit27-21）| **bit20 特性位（0:appspawn，1:init）** | module 4bit<<16 | submodule 4bit<<12 | error 12bit；模块枚举 APPSPAWN_UTILS/SPAWNER/SANDBOX/HNP/DEVICE_DEBUG。旧平面枚举 `AppSpawnErrorCode`（APPSPAWN_OK=0，0xD000000 起）并存（`util/include/appspawn_utils.h:110-153`）。

## hisysevent 事件域
本仓上报：APPSPAWN domain 8 个事件，前缀两种：6 个 SPAWN_*（SPAWN_CHILD_PROCESS_FAIL、SPAWN_PROCESS_DURATION、SPAWN_KEY_EVENT、SPAWN_ABNORMAL_DURATION、SPAWN_MOUNT_FULL、SPAWN_MOUNT_COUNT）+ 2 个 UNLOCK_MOUNT_*（UNLOCK_MOUNT_ALL_DONE、UNLOCK_MOUNT_APP_FAIL），`hisysevent.yaml`）+ STARTUP domain 的 PROCESS_EXIT（`startup_events.yaml`，由 `modules/sysevent/event_reporter.cpp` 在 APP_DIED hook 上报）。阈值：SPAWN_DURATION=200ms、SPAWN_COLDRUN_DURATION=5s。

## kickdog（喂狗定时器）
appspawn 主循环的 10 秒循环 timer（`standard/appspawn_kickdog.c`，`LE_StartTimer(..., INT64_MAX)` 循环），用于向系统 watchdog 证明主循环存活。
