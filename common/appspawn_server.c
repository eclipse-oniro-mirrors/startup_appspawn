/*
 * Copyright (c) 2024 Huawei Device Co., Ltd.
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

#include "appspawn_server.h"

#undef _GNU_SOURCE
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <time.h>
#include <stdio.h>

#include "appspawn_trace.h"
#include "appspawn_utils.h"
#ifndef OHOS_LITE
#include "appspawn_manager.h"
#include "appspawn_modulemgr.h"
#ifndef APPSPAWN_HELPER
#include "ffrt_inner.h"
#endif
#endif
#ifdef APPSPAWN_HISYSEVENT
#include "hisysevent_adapter.h"
#endif

#ifndef APPSPAWN_HELPER
#define MAX_FORK_TIME (30 * 1000)   // 30ms

static void NotifyResToParent(struct AppSpawnContent *content, AppSpawnClient *client, int result)
{
    StartAppspawnTrace("NotifyResToParent");
    APPSPAWN_DUMPI("NotifyResToParent:%{public}d", result);
    APPSPAWN_CHECK(content != NULL && content->notifyResToParent != NULL, FinishAppspawnTrace();
        return, "invalid param");
    content->notifyResToParent(content, client, result);
    FinishAppspawnTrace();
}
#endif

void ProcessExit(int code)
{
    if (code == 0) {
        APPSPAWN_LOGV("ExitCode:%{public}d", code);
    } else {
        APPSPAWN_DUMPI("ExitCode:%{public}d", code);
    }
#ifndef APPSPAWN_EXIT_TEST
#ifdef OHOS_LITE
    _exit(0x7f); // 0x7f user exit
#else
    quick_exit(0);
#endif
#endif
}

#ifdef APPSPAWN_HELPER
__attribute__((visibility("default")))
__attribute__((no_sanitize("cfi")))
_Noreturn
void exit(int code)
{
    char *checkExit = getenv(APPSPAWN_CHECK_EXIT);
    if (checkExit && atoi(checkExit) == getpid()) {
        APPSPAWN_LOGF("Unexpected call: exit(%{public}d)", code);
        abort();
    }
    // hook `exit` to `ProcessExit` to ensure app exit in a clean way
    ProcessExit(code);
    // should not come here
    abort();
}
#endif

#ifndef APPSPAWN_HELPER
#ifndef OHOS_LITE
static int AppSpawnCreateSubspawnChild(AppSpawnContent *content, AppSpawnClient *client)
{
    int ret = AppSpawnHookExecute(STAGE_CREATE_SUBSPAWN_EXECUTE, HOOK_STOP_WHEN_ERROR, content, client);
    NotifyResToParent(content, client, ret);
    AppSpawnEnvClear(content, client);
    return 0;
}
#endif

typedef struct {
    bool coldRun;
    bool allowColdStart;
    bool completed;
    bool isAppspawn;
    int replyResult;
} SpawnChildLifecycle;

typedef int (*SpawnChildStageExecutor)(AppSpawnContent *content, AppSpawnClient *client,
    SpawnChildLifecycle *lifecycle);

typedef struct {
    SpawnChildStageExecutor execute;
} SpawnChildStage;

typedef int (*SpawnChildHookExecutor)(AppSpawnContent *content, AppSpawnClient *client);

static int ExecuteChildHook(AppSpawnContent *content, AppSpawnClient *client,
    const char *traceName, SpawnChildHookExecutor hook)
{
    StartAppspawnTrace(traceName);
    int ret = hook(content, client);
    FinishAppspawnTrace();
    return ret;
}

static int ExecuteClearEnvStage(AppSpawnContent *content, AppSpawnClient *client,
    SpawnChildLifecycle *lifecycle)
{
    if (lifecycle->coldRun) {
        return 0;
    }
    return ExecuteChildHook(content, client, "AppSpawnExecuteClearEnvHook", AppSpawnExecuteClearEnvHook);
}

static int ExecuteColdStartStage(AppSpawnContent *content, AppSpawnClient *client,
    SpawnChildLifecycle *lifecycle)
{
    if (!lifecycle->allowColdStart || (client->flags & APP_COLD_START) == 0 ||
        content->coldStartApp == NULL) {
        return 0;
    }
    if (content->coldStartApp(content, client) == 0) {
        lifecycle->completed = true;
        return 0;
    }
    APPSPAWN_LOGW("AppSpawnChild cold start fail %{public}u", client->id);
    return 0;
}

static int ExecuteSpawningStage(AppSpawnContent *content, AppSpawnClient *client,
    SpawnChildLifecycle *lifecycle)
{
    UNUSED(lifecycle);
    return ExecuteChildHook(content, client, "AppSpawnExecuteSpawningHook", AppSpawnExecuteSpawningHook);
}

static int ExecutePreReplyStage(AppSpawnContent *content, AppSpawnClient *client,
    SpawnChildLifecycle *lifecycle)
{
    int ret = ExecuteChildHook(content, client, "AppSpawnExecutePreReplyHook", AppSpawnExecutePreReplyHook);
    if (lifecycle->coldRun && ret != 0) {
        // Cold-run reports the pre-reply error through its normal result pipe, then
        // continues with post-reply cleanup and target execution as before.
        lifecycle->replyResult = ret;
        return 0;
    }
    return ret;
}

static int ExecuteReplyStage(AppSpawnContent *content, AppSpawnClient *client,
    SpawnChildLifecycle *lifecycle)
{
    if (lifecycle->coldRun) {
        NotifyResToParent(content, client, lifecycle->replyResult);
    } else if (!lifecycle->isAppspawn) {
        NotifyResToParent(content, client, 0);
    }
    return 0;
}

static int ExecutePostReplyAndTargetStage(AppSpawnContent *content, AppSpawnClient *client,
    SpawnChildLifecycle *lifecycle)
{
    (void)ExecuteChildHook(content, client, "AppSpawnExecutePostReplyHook", AppSpawnExecutePostReplyHook);

    int ret = 0;
    if (content->runChildProcessor != NULL) {
        ret = content->runChildProcessor(content, client);
    }
    if (ret != 0) {
        APPSPAWN_CHECK_ONLY_EXPER(lifecycle->isAppspawn || lifecycle->coldRun,
            NotifyResToParent(content, client, ret));
        AppSpawnEnvClear(content, client);
    }
    return 0;
}

static const SpawnChildStage g_spawnChildStages[] = {
    { ExecuteClearEnvStage },
    { ExecuteColdStartStage },
    { ExecuteSpawningStage },
    { ExecutePreReplyStage },
    { ExecuteReplyStage },
    { ExecutePostReplyAndTargetStage },
};

int AppSpawnRunChildLifecycle(AppSpawnContent *content, AppSpawnClient *client, bool coldRun)
{
    APPSPAWN_CHECK(content != NULL && client != NULL, return -1, "Invalid arg for appspawn child");
    APPSPAWN_DUMPI("AppSpawnChild id %{public}u flags:0x%{public}x", client->id, client->flags);
#ifndef OHOS_LITE
    if (!coldRun && GetAppSpawnMsgType((AppSpawningCtx *)client) == MSG_SUBSPAWN_CREATE) {
        return AppSpawnCreateSubspawnChild(content, client);
    }
#endif
    SpawnChildLifecycle lifecycle = {
        .coldRun = coldRun,
        .allowColdStart = !coldRun,
        .completed = false,
        .isAppspawn = (content->mode == MODE_FOR_APP_SPAWN || content->mode == MODE_FOR_APP_COLD_RUN),
        .replyResult = 0,
    };
    for (size_t i = 0; i < sizeof(g_spawnChildStages) / sizeof(g_spawnChildStages[0]); i++) {
        int ret = g_spawnChildStages[i].execute(content, client, &lifecycle);
        if (lifecycle.completed) {
            return 0;
        }
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0,
            NotifyResToParent(content, client, ret);
            AppSpawnEnvClear(content, client);
            return 0);
    }
    return 0;
}

int AppSpawnChild(AppSpawnContent *content, AppSpawnClient *client)
{
    return AppSpawnRunChildLifecycle(content, client, false);
}

APPSPAWN_STATIC int CloneAppSpawn(void *arg)
{
    APPSPAWN_CHECK(arg != NULL, return -1, "Invalid content for appspawn");
    APPSPAWN_DUMPI("CloneNwebSpawn done");
#ifndef APPSPAWN_HELPER
    ffrt_child_init();
#endif
    AppSpawnForkArg *forkArg = (AppSpawnForkArg *)arg;
    ProcessExit(AppSpawnChild(forkArg->content, forkArg->client));
    return 0;
}

#ifndef OHOS_LITE
static void NwebSpawnCloneChildProcess(AppSpawnContent *content, AppSpawnClient *client, pid_t *pid)
{
    AppSpawnForkArg arg;
    arg.client = client;
    arg.content = content;
#ifndef APPSPAWN_TEST
    AppSpawningCtx *property = (AppSpawningCtx *)client;
    uint32_t len = 0;
    char *processType = (char *)(GetAppSpawnMsgExtInfo(property->message, MSG_EXT_NAME_PROCESS_TYPE, &len));
    APPSPAWN_CHECK(processType != NULL, return, "Invalid processType data");

    if (strcmp(processType, "gpu") == 0) {
        *pid = clone(CloneAppSpawn, NULL, CLONE_NEWNET | SIGCHLD, (void *)&arg);
    } else {
        *pid = clone(CloneAppSpawn, NULL, content->sandboxNsFlags | SIGCHLD, (void *)&arg);
    }
#else
    *pid = clone(CloneAppSpawn, NULL, content->sandboxNsFlags | SIGCHLD, (void *)&arg);
#endif
}
#endif

static void AppSpawnForkChildProcess(AppSpawnContent *content, AppSpawnClient *client, pid_t *pid)
{
#ifndef OHOS_LITE
    enum fdsan_error_level errorLevel = fdsan_get_error_level();
#endif
    struct timespec forkStart = {0};
    clock_gettime(CLOCK_MONOTONIC, &forkStart);
    StartAppspawnTrace("AppspawnFork");
    *pid = fork();
    if (*pid == 0) {
        struct timespec forkEnd = {0};
        clock_gettime(CLOCK_MONOTONIC, &forkEnd);
#ifndef OHOS_LITE
        HilogCloseSocketFd();
        // Inherit the error level of the original process
        (void)fdsan_set_error_level(errorLevel);
#endif
        uint64_t diff = DiffTime(&forkStart, &forkEnd);
        APPSPAWN_CHECK_ONLY_LOGW(diff < MAX_FORK_TIME, "fork time %{public}" PRIu64 " us", diff);
        ProcessExit(AppSpawnChild(content, client));
    } else {
        FinishAppspawnTrace();
    }
}

typedef int (*SpawnProcessCreator)(AppSpawnContent *content, AppSpawnClient *client, pid_t *pid);

typedef struct {
    RunMode mode;
    SpawnProcessCreator create;
} SpawnProcessStrategy;

#ifndef OHOS_LITE
static int CreateNwebSpawnProcess(AppSpawnContent *content, AppSpawnClient *client, pid_t *pid)
{
    NwebSpawnCloneChildProcess(content, client, pid);
    return 0;
}
#endif

static int CreateForkSpawnProcess(AppSpawnContent *content, AppSpawnClient *client, pid_t *pid)
{
    AppSpawnForkChildProcess(content, client, pid);
    return 0;
}

static const SpawnProcessStrategy g_spawnProcessStrategies[] = {
#ifndef OHOS_LITE
    { MODE_FOR_NWEB_SPAWN, CreateNwebSpawnProcess },
#endif
    { MODE_INVALID, CreateForkSpawnProcess },
};

static SpawnProcessCreator FindSpawnProcessCreator(RunMode mode)
{
    for (size_t i = 0; i < sizeof(g_spawnProcessStrategies) / sizeof(g_spawnProcessStrategies[0]); i++) {
        if (g_spawnProcessStrategies[i].mode == mode || g_spawnProcessStrategies[i].mode == MODE_INVALID) {
            return g_spawnProcessStrategies[i].create;
        }
    }
    return CreateForkSpawnProcess;
}

int AppSpawnProcessMsg(AppSpawnContent *content, AppSpawnClient *client, pid_t *childPid)
{
    APPSPAWN_CHECK(content != NULL, return -1, "Invalid content for appspawn");
    APPSPAWN_CHECK(client != NULL && childPid != NULL, return -1, "Invalid client for appspawn");
    APPSPAWN_DUMPI("AppSpawnProcessMsg id:%{public}d mode:%{public}d sandboxNsFlags:0x%{public}x",
        client->id, content->mode, content->sandboxNsFlags);

    pid_t pid = 0;
    SpawnProcessCreator creator = FindSpawnProcessCreator(content->mode);
    int createResult = creator(content, client, &pid);
    APPSPAWN_CHECK(createResult == 0, return createResult, "Failed to create spawn process");
    APPSPAWN_CHECK(pid >= 0,
#ifdef APPSPAWN_HISYSEVENT
        ReportKeyEvent(FORK_FAIL);
#endif
        return APPSPAWN_FORK_FAIL, "fork or clone child process error: %{public}d", errno);
    *childPid = pid;
    return 0;
}
#endif
