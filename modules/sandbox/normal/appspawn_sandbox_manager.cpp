/*
 * Copyright (C) 2025 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "securec.h"
#include "appspawn_hook.h"
#include "appspawn_manager.h"
#include "appspawn_trace.h"
#include "appspawn_utils.h"
#include "sandbox_core.h"

#define USER_ID_SIZE 16
#define DIR_MODE 0711

int32_t SetAppSandboxProperty(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_CHECK(property != nullptr, return -1, "Invalid appspawn client");
    APPSPAWN_CHECK(content != nullptr, return -1, "Invalid appspawn content");

    if (IsSubSpawnMode(content)) {
        return 0;
    }
    if (property->message != nullptr && property->message->msgHeader.msgType == MSG_SUBSPAWN_CREATE) {
        APPSPAWN_CHECK(CheckAppMsgFlagsSet(property, APP_FLAGS_ISOLATED_SANDBOX_TYPE),
        return APPSPAWN_SANDBOX_INVALID,
            "Subspawn isolate sandbox configuration is unavailable or disabled");
    }

    int ret = 0;
    // no sandbox
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_NO_SANDBOX)) {
        return 0;
    }
    if ((content->content.sandboxNsFlags & CLONE_NEWPID) == CLONE_NEWPID) {
        ret = getprocpid();
        if (ret < 0) {
            APPSPAWN_LOGE("Failed to get proc pid in new pid namespace result %{public}d", ret);
            return ret;
        }
    }
    uint32_t sandboxNsFlags = CLONE_NEWNS;

    if (OHOS::AppSpawn::SandboxCore::NeedNetworkIsolated(property)) {
        sandboxNsFlags |= content->content.sandboxNsFlags & CLONE_NEWNET ? CLONE_NEWNET : 0;
    }

    APPSPAWN_LOGV("SetAppSandboxProperty sandboxNsFlags 0x%{public}x", sandboxNsFlags);

    StartAppspawnTrace("SetAppSandboxProperty");
    if (IsNWebSpawnMode(content)) {
        ret = OHOS::AppSpawn::SandboxCore::SetAppSandboxPropertyNweb(content, property, sandboxNsFlags);
    } else {
        ret = OHOS::AppSpawn::SandboxCore::SetAppSandboxProperty(content, property, sandboxNsFlags);
    }
    FinishAppspawnTrace();
    // for module test do not create sandbox, use APP_FLAGS_IGNORE_SANDBOX to ignore sandbox result
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_IGNORE_SANDBOX)) {
        APPSPAWN_LOGW("Do not care sandbox result %{public}d", ret);
        return 0;
    }
    return ret;
}

static int SpawnMountDirToShared(AppSpawnMgr *content, AppSpawningCtx *property)
{
    if (!IsNWebSpawnMode(content) && !IsSubSpawnMode(content)) {
        // mount dynamic directory
        MountToShared(content, property);
    }
    return 0;
}

static int UninstallDebugSandbox(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_CHECK(property != nullptr && content != nullptr, return -1,
        "Invalid appspawn client or property");
    return OHOS::AppSpawn::SandboxCore::UninstallDebugSandbox(content, property);
}

static int InstallDebugSandbox(AppSpawnMgr *content, AppSpawningCtx *property)
{
    if (IsSubSpawnMode(content) || GetAppSpawnMsgType(property) == MSG_SUBSPAWN_CREATE) {
        return 0;
    }
    APPSPAWN_CHECK(property != nullptr && content != nullptr, return -1,
        "Invalid appspawn client or property");
    return OHOS::AppSpawn::SandboxCore::InstallDebugSandbox(content, property);
}

// Deliver the Download dir dec rule for checkpoint worker requests only.
// Must always return 0: the worker is already alive when this hook runs, and
// a non-zero return would abort the spawn after creation.
static int SpawnWorkerDecPolicy(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_CHECK(content != nullptr && property != nullptr, return 0, "Invalid param for worker dec policy");
    if (!IsAppSpawnMode(content)) {
        return 0;
    }
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_SPAWN_IMAGE_PROCESS)) {
        return 0;
    }
    if (GetAppSpawnMsgInfo(property->message, TLV_CHECK_POINT_INFO) == nullptr) {
        return 0;
    }
    int32_t ret = OHOS::AppSpawn::SandboxCore::SetDecDownloadPolicy(property);
    APPSPAWN_CHECK_ONLY_LOGW(ret == 0, "SpawnWorkerDecPolicy ret %{public}d, worker Download dec missing", ret);
    return 0;
}

MODULE_CONSTRUCTOR(void)
{
    APPSPAWN_LOGV("Load sandbox module ...");
    (void)AddServerStageHook(STAGE_SERVER_PRELOAD, HOOK_PRIO_SANDBOX,
                             OHOS::AppSpawn::SandboxCommon::LoadAppSandboxConfigCJson);
    (void)AddPreloadHook(HOOK_PRIO_COMMON, OHOS::AppSpawn::SandboxCore::LoadCloneAppGrantDownloadConfig);
    (void)AddAppSpawnHook(STAGE_PARENT_PRE_FORK, HOOK_PRIO_COMMON, SpawnMountDirToShared);
    (void)AddAppSpawnHook(STAGE_CHILD_EXECUTE, HOOK_PRIO_SANDBOX, SetAppSandboxProperty);
    (void)AddAppSpawnHook(STAGE_CREATE_SUBSPAWN_EXECUTE, HOOK_PRIO_SANDBOX, SetAppSandboxProperty);
    // Runs after CreateWorkerProcessHook: skipped automatically when worker
    // creation fails (HOOK_STOP_WHEN_ERROR aborts the chain).
    (void)AddAppSpawnHook(STAGE_PARENT_BOOT_IMG, HOOK_PRIO_SANDBOX, SpawnWorkerDecPolicy);
    (void)AddAppSpawnHook(STAGE_PARENT_UNINSTALL, HOOK_PRIO_SANDBOX, UninstallDebugSandbox);
    (void)AddAppSpawnHook(STAGE_PARENT_PRE_FORK, HOOK_PRIO_SANDBOX, InstallDebugSandbox);
    (void)AddServerStageHook(STAGE_SERVER_EXIT, HOOK_PRIO_SANDBOX,
                             OHOS::AppSpawn::SandboxCommon::FreeAppSandboxConfigCJson);
}
