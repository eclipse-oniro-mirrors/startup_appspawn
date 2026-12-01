# 业务背景

## 应用定位

### 核心职责
startup_appspawn 部件（`bundle.json` 部件名 `appspawn`，子系统 `startup`，version 3.1）是 OpenHarmony 的**应用进程孵化器**：接受应用程序框架（AbilityManagerService 等）的命令，fork 出应用/渲染/native 进程，为其设置权限（uid/gid/caps/tokenId/seccomp/SELinux 域），挂载应用沙箱，并调用应用框架入口。核心处理对象为"孵化请求消息 → 子进程形态"。

- 服务端：本地 socket 监听（`standard/appspawn_service.c`），单线程事件循环处理 TLV 消息（孵化、dump、解锁挂载、lockstatus、devicedebug、ArkWeb 引擎装卸、checkpoint 镜像/工作进程等 19 类消息；`AppSpawnMsgType` 为 19 个有效枚举值（08895f67 基线）+ 哨兵 `MAX_TYPE_INVALID`）；
- 孵化执行：fork/clone + 分阶段 hook 链（STAGE_PARENT_*/STAGE_CHILD_*）完成沙箱、uid/gid、caps、APL/DEC、代码签名等设置（`modules/` 各模块）；
- 多变体：同一组源码编译出 5 个可执行（appspawn/nwebspawn/nativespawn/cjappspawn/hybridspawn，`standard/BUILD.gn`），另有 DF 变体 appspawndf 与小型系统 lite 版（`lite/`）；
- 客户端 SDK：`interfaces/innerkits/client`（appspawn_client，34 个导出符号）与 dec_util（`interfaces/innerkits/dec_util/include/dec_api.h`）、hnpapi 两个附加 inner-kits。

适配 small/standard 两类系统（`bundle.json` adapted_system_type: `["small","standard"]`）。

### 职责边界（本组件不负责）
- **不管理应用生命周期**：应用的启动/调度/退出策略归 AbilityManagerService（abilitymgr）；appspawn 只响应孵化与辅助控制消息。
- **不孵化系统原生服务**：系统服务由 startup_init 的 init（PID 1）fork；appspawn 本身也只是 init 管理的一个服务（`appspawn.cfg`，critical [1,4,240]）。
- **不做 Binder 服务端**：标准系统不注册 samgr 服务，纯本地 socket；lite 版才向 samgr_lite 注册服务名 "appspawn"。
- **不定义权限规则本体**：APL/tokenId/内核权限数据由 access_token 子件（ATM）与内核 SPM 维护，appspawn 负责校验、重建消息与引用计数配合（`modules/spm/`）。
- **不负责沙箱目录策略内容**：`appdata-sandbox*.json` 定义挂载布局，安装与执行由 appspawn 按配置完成；文件加密（fscrypt）与 DEC 设备驱动不在本仓。
- **不包含 ArkWeb/ACE 运行时**：`modules/ace_adapter`、`modules/nweb_adapter` 只做预加载、入口调用与 fd 转交，运行时归 arkcompiler/webview。
- **lite 版裁剪**：无 TLV/hook 引擎/沙箱/SPM/prefork，JSON 消息 + samgr_lite IPC（`lite/`）。

## 系统上下文

```plantuml
@startuml
skinparam componentStyle rectangle
actor "init (PID 1)" as init
actor "AbilityManagerService / app_fwk_update /\nstorage_manager / shell(开发者模式)" as appfwk
actor "ArkWeb / nweb 客户端" as nwebclient
actor "内核" as kernel
actor "HiSysEvent / HiTrace" as dfx

package "startup_appspawn" {
  component "appspawn 服务进程\n(standard/appspawn_service.c + appspawn_msgmgr.c + appspawn_appmgr.c)" as server
  component "模块 (.so)\nmodules/{common,sandbox,spm,ace_adapter,\nnweb_adapter,native_adapter,asan}" as modules
  component "module_engine\n(STAGE_* hook + libappspawn.stub.json)" as engine
  component "appspawn 客户端库\ninterfaces/innerkits/client" as client
  component "lite 版\n(samgr_lite 服务 \"appspawn\")" as lite
  component "hnp / devicedebug CLI" as clis
}
actor "被孵化的应用/渲染/\nnative/CJ/混合 进程" as child

init --> server : 按 appspawn.cfg 拉起\n预建 AppSpawn socket(GetControlSocket)
appfwk --> client : AppSpawnClientSendMsg 等
nwebclient --> client : NWebSpawn 请求
client --> server : AppSpawn/NWebSpawn/... socket\nTLV + SCM_RIGHTS
server --> engine : HookExecute(STAGE_*)
engine --> modules : AddXxxHook 注册
server --> child : fork/clone + 属性设置 + exec\n(ace/nweb/native runChildProcessor)
server --> kernel : setuid/setgid/capset/seccomp/\nmount(沙箱)/ioctl(/dev/dec /dev/xpm /dev/encaps /dev/sysload)
child --> dfx : 进程退出 JSON(SpawnListenFd)\n-> server -> HiSysEvent
kernel --> server : SIGCHLD/SIGTERM(signalfd)
lite --> appfwk : samgr_lite JSON 消息(ID_CALL_CREATE_SERVICE)
clis --> client : MSG_DEVICE_DEBUG / HNP
@enduml
```

关键外部接口：
- socket：init 按 cfg 预建并监听（`AppSpawn`/`NWebSpawn`/`CJAppSpawn`/`NativeSpawn`/`HybridSpawn`/`AppSpawndf`，标准 libc 构建下目录 `/dev/unix/socket/`，见 `modules/module_engine/include/appspawn_msg.h` 与 `util/include/appspawn_utils.h`）；appspawn 经 `GetControlSocket` 取回（`standard/appspawn_service.c:1777` `CreateAppSpawnServer`）。
- 连接白名单：uid ∈ {0(root), 3350(app_fwk_update), 5523(foundation/AbilityManagerService), 1090(storage_manager)}，开发者模式下放行 shell(2000)（`OnConnectionUserCheck`，`standard/appspawn_service.c:460-481`）。
- 共享内存：prefork/cold-run 消息经 `/data/service/el1/startup/<spawnName>/` 下 mmap 文件传递（`APPSPAWN_MSG_DIR`）。

## 核心输入

| 输入 | 来源 | 主要内容 | 触发时机 |
|---|---|---|---|
| 孵化请求（MSG_APP_SPAWN / MSG_SPAWN_NATIVE_PROCESS） | AbilityManagerService 等经客户端库 | `AppSpawnMsg` 头 + TLV（bundle/DAC/domain/accessToken/owner/permission/internet/checkpoint）+ 扩展 TLV（render-cmd、AppEnv、HspList、Overlay 等 23 种）+ SCM_RIGHTS fd | AbilityManagerService 启动 ability |
| 参数 | 系统参数服务 | `bootevent.boot.completed`（prefork 门槛）、`persist.sys.prefork.enable`、`startup.appspawn.lockstatus_<uid>`、`persist.appspawn.hybridspawn.enable`（hybridspawn 服务门控）、`persist.appspawn.hybridspawn.unified`（ace_adapter 预载语言选择，cfg 要求为 false） | 运行期 |
| 信号 | 内核 | SIGCHLD（子进程退出）、SIGTERM（停止） | signalfd 融入事件循环 |
| pipe 消息 | prefork 保留子进程 | `AppSpawnPipeMsg`（MSG_APP_SPAWN prefork 变体 / MSG_LOCK_STATUS 解锁） | prefork 场景父→子 |
| 控制类消息（17 类） | begetctl/devicedebug/AbilityManagerService | MSG_DUMP、MSG_BEGET_CMD、MSG_BEGET_SPAWNTIME、MSG_UPDATE_MOUNT_POINTS、MSG_RESTART_SPAWNER、MSG_DEVICE_DEBUG、MSG_UNINSTALL_DEBUG_HAP、MSG_LOCK_STATUS、MSG_OBSERVE_PROCESS_SIGNAL_STATUS、MSG_LOAD_WEBLIB_IN_APPSPAWN、MSG_UNLOAD_WEBLIB_IN_APPSPAWN、MSG_SPAWN_IMAGE_PROCESS、MSG_SPAWN_WORKER_PROCESS、MSG_GET_RENDER_TERMINATION_STATUS、MSG_SPAWN_SERVICE_BIN、MSG_SUBSPAWN_CREATE、MSG_SUBSPAWN_SHUTDOWN | 调试/锁屏/渲染/解锁/ArkWeb/checkpoint/subspawn |
| 沙箱/预加载配置 | `etc/sandbox/appdata-sandbox*.json`、`etc/appspawn/appspawn_preload.json`、`appspawn_preload_ets.json`、`appspawn_systemLib.json`、`appspawn_prelink_dso_list`、`etc/clone_app/clone_app_download_folder.json` | 挂载段、NAPI/ETS 预载清单、prelink dso、分身授权 | 服务启动（STAGE_SERVER_PRELOAD） |
| lite 消息（小型系统） | samgr_lite（仅 AbilityManagerService 有权） | JSON `{"bundleName","identityID","uID","gID","capability"}`（bundleName 7-127 字节、identityID 1-24 字节、capability ≤10） | ID_CALL_CREATE_SERVICE |

## 核心输出

| 输出 | 接收方 | 业务作用 |
|---|---|---|
| 孵化出的进程 | 应用框架 | 已完成沙箱/uid/gid/caps/tokenId/seccomp/SELinux/进程名/调度设置的子进程，进入 ace/nweb/native 入口 |
| 孵化响应 `AppSpawnResponseMsg`（result/pid/checkPointId） | 客户端（AbilityManagerService） | 同步告知结果与子进程 pid；错误码经 `util/include/appspawn_error.h` 打包 |
| 进程退出 JSON `{pid,uid,signal,bundleName}` | 经 `SpawnListenFd` 写入 AbilityManagerService 注册的管道 fd | 应用死亡通知（`WriteSignalInfoToFd`） |
| 渲染终止状态 | ArkWeb（MSG_GET_RENDER_TERMINATION_STATUS） | diedQueue（≤5 条）保存的 nweb 子进程退出状态 |
| hisysevent | HiSysEvent | SPAWN_CHILD_PROCESS_FAIL、SPAWN_PROCESS_DURATION、SPAWN_MOUNT_FULL、UNLOCK_MOUNT_* 等（`hisysevent.yaml` 8 个 + `startup_events.yaml` PROCESS_EXIT） |
| 系统参数写入 | init 参数服务 | `bootevent.appspawn.started=true`（启动完成标记，带重试） |
| 内核 ioctl | /dev/dec、/dev/xpm、/dev/encaps、/dev/sysload、/dev/qos_sched_ctrl | DEC 策略、代码签名属性、进程类型/权限、kill 原因、QoS |
| 停机联动 | init | `startup.device.ctl` 参数监听（cgroup 模块联动优雅停机）、SIGTERM 时 kill 全部子进程 |
