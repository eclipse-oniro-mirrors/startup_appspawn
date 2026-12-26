/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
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
#include "appspawn_hook.h"
#include "appspawn_manager.h"
#include "appspawn_utils.h"
#include "preload_client.h"
#include "securec.h"

static int CheckSupportDfxColdStart(const AppSpawningCtx *property)
{
    if (property->client.flags & APP_COLD_START) {
        APPSPAWN_LOGW("Asan cold start is already enabled, do not enable dfx cold start");
        return APPSPAWN_PRELOAD_DFX_NOT_ALLOW;
    }

    /* Sanitizer apps are handled by asan in the child, invisible to the APP_COLD_START
       check above; yield here so the dfx setenv never overwrites the sanitizer LD_PRELOAD */
    if (CheckAppMsgFlagsSet(property, APP_FLAGS_UBSAN_ENABLED) ||
        CheckAppMsgFlagsSet(property, APP_FLAGS_ASANENABLED) ||
        CheckAppMsgFlagsSet(property, APP_FLAGS_TSAN_ENABLED) ||
        CheckAppMsgFlagsSet(property, APP_FLAGS_HWASAN_ENABLED)) {
        APPSPAWN_LOGW("Sanitizer cold start is enabled later, do not enable dfx cold start");
        return APPSPAWN_PRELOAD_DFX_NOT_ALLOW;
    }

    if (CheckEnabled("startup.appspawn.dfx.root.preload", "true")) {
        return 0;
    }

    if (!CheckAppMsgFlagsSet(property, APP_FLAGS_DEBUG_SIGN) ||
        !CheckEnabled("const.security.developermode.state", "true") ||
        !CheckEnabled("hiviewdfx.hiprofiler.preload", "1")) {
        return APPSPAWN_PRELOAD_DFX_NOT_ALLOW;
    }

    return 0;
}

#define DFX_PRELOAD_PATH_LEN 256

/*
 * SetDfxPreloadSpawningFlag - Decide the dfx cold start in the parent process
 * APP_COLD_START flag must be set before fork: the 10s watcher tier (same as asan)
 * and the prefork bypass depend on it. APP_DFX_PRELOAD flag marks a dfx-initiated
 * cold start for the child hook. The so list is checked by the child hook instead;
 * always returns 0, degrade never aborts.
 */
APPSPAWN_STATIC int SetDfxPreloadSpawningFlag(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_CHECK(content != nullptr && property != nullptr, return 0, "Invalid content or property");
    APPSPAWN_CHECK_ONLY_EXPER(GetAppSpawnMsgType(property) != MSG_SPAWN_NATIVE_PROCESS, return 0);
    APPSPAWN_CHECK_ONLY_EXPER(!IsDaemonBinProperty(property), return 0);
    if (IsSubSpawnMode(content) || IsSubspawnInstanceCreate(content, property)) {
        return 0;
    }
    if (CheckSupportDfxColdStart(property) != 0) {
        return 0;
    }

    const char *bundleName = GetBundleName(property);
    APPSPAWN_CHECK(bundleName != nullptr, return 0, "Can not get bundle name");

    property->client.flags |= APP_COLD_START;
    property->client.flags |= APP_DFX_PRELOAD;
    APPSPAWN_LOGI("SetDfxPreloadSpawningFlag cold start decided for %{public}s", bundleName);
    return 0;
}

/*
 * SetDfxPreloadEnableEnv - Inject the preload so list into LD_PRELOAD in the child
 * (STAGE_CHILD_PRE_COLDBOOT, before AppSpawnChild checks APP_COLD_START). setenv must
 * live in the child: the parent env is process-wide. When the so list is missing or
 * invalid, clear the flags to fall back to the normal spawn.
 */
APPSPAWN_STATIC int SetDfxPreloadEnableEnv(AppSpawnMgr *content, AppSpawningCtx *property)
{
    APPSPAWN_CHECK(content != nullptr && property != nullptr, return 0, "Invalid content or property");
    APPSPAWN_CHECK_ONLY_EXPER(!IsDaemonBinProperty(property), return 0);
    /* Inject only requests flagged by the parent-stage decision */
    if (!(property->client.flags & APP_DFX_PRELOAD)) {
        return 0;
    }
    const char *bundleName = GetBundleName(property);
    if (bundleName == nullptr) {
        APPSPAWN_LOGW("Failed to get bundle name, degrade to normal spawn");
        property->client.flags &= ~(APP_COLD_START | APP_DFX_PRELOAD);
        return 0;
    }

    char buff[DFX_PRELOAD_PATH_LEN] = {0};
    bool ret = GetPreloadSoList(bundleName, buff, sizeof(buff));
    if (!ret || strlen(buff) == 0 || strstr(buff, "..") != nullptr) {
        APPSPAWN_LOGW("Failed to get valid preload so list, degrade to normal spawn");
        property->client.flags &= ~(APP_COLD_START | APP_DFX_PRELOAD);
        return 0;
    }

    /* If there are multiple lib so in the preload path, they should be separated by colons */
    APPSPAWN_LOGI("SetDfxPreloadEnableEnv cold start app %{public}s load %{public}s", bundleName, buff);
    if (setenv("LD_PRELOAD", buff, 1) != 0) {
        APPSPAWN_LOGW("Failed to setenv LD_PRELOAD, degrade to normal spawn");
        property->client.flags &= ~(APP_COLD_START | APP_DFX_PRELOAD);
        return 0;
    }
    return 0;
}

MODULE_CONSTRUCTOR(void)
{
    /* HOOK_PRIO_COMMON < HOOK_PRIO_DFX_PRELOAD < HOOK_PRIO_RACEGUARD */
    AddAppSpawnHook(STAGE_PARENT_PRE_FORK, HOOK_PRIO_DFX_PRELOAD, SetDfxPreloadSpawningFlag);
    AddAppSpawnHook(STAGE_CHILD_PRE_COLDBOOT, HOOK_PRIO_DFX_PRELOAD, SetDfxPreloadEnableEnv);
}
