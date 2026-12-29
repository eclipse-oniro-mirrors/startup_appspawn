/*
 * Copyright (c) 2025 Huawei Device Co., Ltd.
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

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "securec.h"
#include "appspawn_modulemgr.h"
#include "appspawn_service.h"
#include "appspawn_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

APPSPAWN_STATIC int GetCgroupPath(const AppSpawnedProcessInfo *appInfo, char *buffer, uint32_t bufferLen);
APPSPAWN_STATIC int WriteToFile(const char *path, int truncated, pid_t pids[], uint32_t count);
APPSPAWN_STATIC int ProcessMgrRemoveApp(const AppSpawnMgr *content, const AppSpawnedProcessInfo *appInfo);
APPSPAWN_STATIC int ProcessMgrAddApp(const AppSpawnMgr *content, const AppSpawnedProcessInfo *appInfo);

#ifdef __cplusplus
}
#endif

using namespace testing;
using namespace testing::ext;
using namespace OHOS;

namespace OHOS {
class AppSpawnCGroupTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}
    void SetUp()
    {
        CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        const TestInfo *info = UnitTest::GetInstance()->current_test_info();
        GTEST_LOG_(INFO) << info->test_suite_name() << "." << info->name() << " start";
        APPSPAWN_LOGI("%{public}s.%{public}s start", info->test_suite_name(), info->name());
    }
    void TearDown()
    {
        const TestInfo *info = UnitTest::GetInstance()->current_test_info();
        GTEST_LOG_(INFO) << info->test_suite_name() << "." << info->name() << " end";
        APPSPAWN_LOGI("%{public}s.%{public}s end", info->test_suite_name(), info->name());
        DeleteAppSpawnMgr(GetAppSpawnMgr());
    }
};

namespace {
constexpr uint32_t CGROUP_TEST_APPUID = 20000021;  // appUid fixture (200000 * 100 + 21)
}

static AppSpawnedProcess *CreateTestAppInfo(const char *name)
{
    AppSpawnedProcess *appInfo = reinterpret_cast<AppSpawnedProcess *>(malloc(sizeof(AppSpawnedProcess) +
                                 strlen(name) + 1));
    APPSPAWN_CHECK(appInfo != nullptr, return nullptr, "Failed to create appInfo");
    appInfo->pid = 33;
    appInfo->appUid = CGROUP_TEST_APPUID;
    appInfo->max = 0;
    appInfo->exitStatus = 0;
    appInfo->isDaemonBin = false;
    int ret = strcpy_s(appInfo->name, strlen(name) + 1, name);
    APPSPAWN_CHECK(ret == 0,
        free(appInfo); return nullptr, "Failed to strcpy process name");
    OH_ListInit(&appInfo->node);
    return appInfo;
}

static int GetTestCGroupFilePath(const AppSpawnedProcess *appInfo, const char *fileName, char *path, bool create)
{
    int ret = GetCgroupPath(appInfo, path, PATH_MAX);
    APPSPAWN_CHECK(ret == 0, return errno, "Failed to get real path errno: %{public}d", errno);
    (void)CreateSandboxDir(path, 0755);  // 0755 default mode
    ret = strcat_s(path, PATH_MAX, fileName);
    APPSPAWN_CHECK(ret == 0, return errno, "Failed to strcat_s errno: %{public}d", errno);
    if (create) {
        FILE *file = fopen(path, "w");
        APPSPAWN_CHECK(file != nullptr, return errno, "Create file fail %{public}s errno: %{public}d", path, errno);
        fclose(file);
    }
    return 0;
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_001, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;
    const char name[] = "app-test-001";
    do {
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");
        char path[PATH_MAX] = {};
        ret = GetCgroupPath(appInfo, path, sizeof(path));
        APPSPAWN_CHECK(ret == 0, break, "Failed to get real path errno: %{public}d", errno);
        APPSPAWN_CHECK(strstr(path, "200") != nullptr && strstr(path, "33") != nullptr && strstr(path, name) != nullptr,
            break, "Invalid path: %s", path);
    } while (0);
    if (appInfo) {
        free(appInfo);
    }
    ASSERT_EQ(ret, 0);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_002, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;
    AppSpawnContent *content = nullptr;
    FILE *file = nullptr;
    const char name[] = "app-test-001";
    do {
        char path[PATH_MAX] = {};
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");

        ret = GetTestCGroupFilePath(appInfo, "cgroup.procs", path, true);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);
        content = AppSpawnCreateContent(APPSPAWN_SOCKET_NAME, path, sizeof(path), MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK_ONLY_EXPER(content != nullptr, break);
        // spawn prepare process
        ProcessMgrHookExecute(STAGE_SERVER_APP_ADD, content, appInfo);

        // add success
        ret = GetTestCGroupFilePath(appInfo, "cgroup.procs", path, false);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);
        // write pid
        pid_t pids[] = {100, 101, 102};
        ret = WriteToFile(path, 0, pids, 3);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);

        ret = -1;
        file = fopen(path, "r");
        APPSPAWN_CHECK(file != nullptr, break, "Open file fail %{public}s errno: %{public}d", path, errno);
        pid_t pid = 0;
        ret = -1;
        while (fscanf_s(file, "%d\n", &pid) == 1 && pid > 0) {
            APPSPAWN_LOGV("pid %{public}d %{public}d", pid, appInfo->pid);
            if (pid == appInfo->pid) {
                ret = 0;
                break;
            }
        }
        APPSPAWN_CHECK(ret == 0, break, "Error no pid write to path errno: %{public}d", errno);

    } while (0);
    if (appInfo) {
        free(appInfo);
    }
    if (file) {
        fclose(file);
    }
    AppSpawnDestroyContent(content);
    LE_StopLoop(LE_GetDefaultLoop());
    LE_CloseLoop(LE_GetDefaultLoop());
    ASSERT_EQ(ret, 0);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_003, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;
    AppSpawnContent *content = nullptr;
    const char name[] = "app-test-001";
    do {
        char path[PATH_MAX] = {};
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");

        content = AppSpawnCreateContent(APPSPAWN_SOCKET_NAME, path, sizeof(path), MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK_ONLY_EXPER(content != nullptr, break);
        ret = ProcessMgrHookExecute(STAGE_SERVER_APP_DIED, content, appInfo);
    } while (0);
    if (appInfo) {
        free(appInfo);
    }
    AppSpawnDestroyContent(content);
    LE_StopLoop(LE_GetDefaultLoop());
    LE_CloseLoop(LE_GetDefaultLoop());
    ASSERT_EQ(ret, 0);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_004, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;
    AppSpawnContent *content = nullptr;
    FILE *file = nullptr;
    const char name[] = "app-test-001";
    do {
        char path[PATH_MAX] = {};
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");
        appInfo->pid = 44;  // 44 test pid

        content = AppSpawnCreateContent(NWEBSPAWN_SOCKET_NAME, path, sizeof(path), MODE_FOR_NWEB_SPAWN);
        APPSPAWN_CHECK_ONLY_EXPER(content != nullptr, break);
        ProcessMgrHookExecute(STAGE_SERVER_APP_ADD, content, appInfo);
        // add success
        ret = GetCgroupPath(appInfo, path, sizeof(path));
        APPSPAWN_CHECK(ret == 0, break, "Failed to get real path errno: %{public}d", errno);
        ret = strcat_s(path, sizeof(path), "cgroup.procs");
        APPSPAWN_CHECK(ret == 0, break, "Failed to strcat_s errno: %{public}d", errno);
        // do not write for nwebspawn, so no file
        file = fopen(path, "r");
        APPSPAWN_CHECK(file == nullptr, break, "Find file %{public}s ", path);
    } while (0);
    if (appInfo) {
        free(appInfo);
    }
    if (file) {
        fclose(file);
    }
    AppSpawnDestroyContent(content);
    LE_StopLoop(LE_GetDefaultLoop());
    LE_CloseLoop(LE_GetDefaultLoop());
    ASSERT_EQ(ret, 0);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_005, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;
    AppSpawnContent *content = nullptr;
    const char name[] = "app-test-001";
    do {
        char path[PATH_MAX] = {};
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");

        content = AppSpawnCreateContent(APPSPAWN_SOCKET_NAME, path, sizeof(path), MODE_FOR_NWEB_SPAWN);
        APPSPAWN_CHECK_ONLY_EXPER(content != nullptr, break);
        ret = ProcessMgrHookExecute(STAGE_SERVER_APP_DIED, content, appInfo);
    } while (0);
    if (appInfo) {
        free(appInfo);
    }
    AppSpawnDestroyContent(content);
    LE_StopLoop(LE_GetDefaultLoop());
    LE_CloseLoop(LE_GetDefaultLoop());
    ASSERT_EQ(ret, 0);
}

/**
 * @brief in appspawn service, add and delete app
 *
 */
HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_006, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;
    AppSpawnContent *content = nullptr;
    const char name[] = "app-test-001";
    do {
        char path[PATH_MAX] = {};
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");

        ret = GetTestCGroupFilePath(appInfo, "cgroup.procs", path, true);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);
        content = AppSpawnCreateContent(APPSPAWN_SOCKET_NAME, path, sizeof(path), MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK_ONLY_EXPER(content != nullptr, break);
        ProcessMgrHookExecute(STAGE_SERVER_APP_ADD, content, appInfo);

        // add success
        ret = GetTestCGroupFilePath(appInfo, "cgroup.procs", path, false);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);
        // write pid
        pid_t pids[] = {100, 101, 102};
        ret = WriteToFile(path, 0, pids, 3);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);

        AppSpawnedProcess *appInfo2 = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo2 != nullptr, break, "Failed to create appInfo");
        OH_ListAddTail(&GetAppSpawnMgr()->appQueue, &appInfo2->node);
        appInfo2->pid = 102;
        ProcessMgrHookExecute(STAGE_SERVER_APP_ADD, content, appInfo2);
        // died
        ProcessMgrHookExecute(STAGE_SERVER_APP_DIED, content, appInfo);
        OH_ListRemove(&appInfo2->node);
        free(appInfo2);
    } while (0);
    if (appInfo) {
        free(appInfo);
    }
    AppSpawnDestroyContent(content);
    LE_StopLoop(LE_GetDefaultLoop());
    LE_CloseLoop(LE_GetDefaultLoop());
    ASSERT_EQ(ret, 0);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_007, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;
    const char name[] = "app-test-001";
    do {
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");
        char path[PATH_MAX] = {};
        ret = GetCgroupPath(appInfo, path, -1);
    } while (0);
    if (appInfo) {
        free(appInfo);
    }
    ASSERT_NE(ret, 0);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_008, TestSize.Level0)
{
    pid_t pids[] = {100, 101, 102};
    int ret = WriteToFile(nullptr, -1, pids, 3);
    ASSERT_NE(ret, 0);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_009, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;
    AppSpawnContent *content = nullptr;
    const char name[] = "app-test-001";
    do {
        char path[PATH_MAX] = {};
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");

        ret = GetTestCGroupFilePath(appInfo, "cgroup.procs", path, true);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);
        content = AppSpawnCreateContent(APPSPAWN_SOCKET_NAME, path, sizeof(path), MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK_ONLY_EXPER(content != nullptr, break);
        // spawn prepare process
        ProcessMgrHookExecute(STAGE_SERVER_APP_ADD, content, appInfo);

        // add success
        ret = GetTestCGroupFilePath(appInfo, "cgroup.procs", path, false);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);
        // write pid
        pid_t pids[] = {100, 101, 102, 103};
        ret = WriteToFile(path, 0, pids, 3);

    } while (0);
    if (appInfo) {
        free(appInfo);
    }
    AppSpawnDestroyContent(content);
    LE_StopLoop(LE_GetDefaultLoop());
    LE_CloseLoop(LE_GetDefaultLoop());
    ASSERT_EQ(ret, 0);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_010, TestSize.Level0)
{
    int ret = ProcessMgrRemoveApp(nullptr, nullptr);
    ASSERT_EQ(ret, -1);
    AppSpawnMgr *mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
    ret = ProcessMgrRemoveApp(mgr, nullptr);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, -1);
}

HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_011, TestSize.Level0)
{
    int ret = ProcessMgrAddApp(nullptr, nullptr);
    ASSERT_EQ(ret, -1);
    AppSpawnMgr *mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
    ret = ProcessMgrAddApp(mgr, nullptr);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, -1);
}

// App_Spawn_CGroup_012 的记录文件检视 helper（纯扫描/读取, 断言留在用例体内）
static int CGroupFileHasPid(const char *path, pid_t pid)
{
    FILE *file = fopen(path, "r");
    if (file == nullptr) {
        APPSPAWN_LOGE("Open file fail %{public}s errno: %{public}d", path, errno);
        return -1;
    }
    pid_t cur = 0;
    int found = 0;
    while (fscanf_s(file, "%d\n", &cur) == 1 && cur > 0) {
        if (cur == pid) {
            found = 1;
            break;
        }
    }
    (void)fclose(file);
    return found;
}

// 读取 fork_denied 文件首字节: 返回读取字节数（0=空文件）, firstByte 带回首字节;
// 打开失败返回 -1
static int ReadForkDeniedFirstByte(const char *path, char &firstByte)
{
    FILE *file = fopen(path, "r");
    if (file == nullptr) {
        APPSPAWN_LOGE("Open file fail %{public}s errno: %{public}d", path, errno);
        return -1;
    }
    char buf[2] = {0};
    int n = static_cast<int>(fread(buf, 1, 1, file));
    (void)fclose(file);
    firstByte = buf[0];
    return n;
}

// agentbin 存活记录参与 cgroup 记账（同普通 app）, daemonbin 记录被跳过（SDD daemon 跳过点应用级语义）:
// ADD 侧: daemonbin 直接跳过不写 pid; agentbin 追加写入自身 pid。
// DIED 侧: daemonbin 跳过移除路径; agentbin 走完整 RemoveApp（SetForkDenied 写 "1" 到 fork_denied）。
// 对照组两条记录同名同 pid 同 appUid, 命中同一 cgroup 目录; fork_denied 预置为空文件
// （真实环境为 cgroupfs 伪文件, SetForkDeniedByPath 以 O_RDWR 打开不创建）。
HWTEST_F(AppSpawnCGroupTest, App_Spawn_CGroup_012, TestSize.Level0)
{
    int ret = -1;
    AppSpawnedProcess *appInfo = nullptr;    // agentbin 存活记录（isDaemonBin = false）
    AppSpawnedProcess *daemonInfo = nullptr; // daemonbin 对照记录（isDaemonBin = true）
    AppSpawnContent *content = nullptr;
    const char name[] = "agentbin-test-012";
    do {
        char path[PATH_MAX] = {};
        char denyPath[PATH_MAX] = {};
        appInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(appInfo != nullptr, break, "Failed to create appInfo");
        daemonInfo = CreateTestAppInfo(name);
        APPSPAWN_CHECK(daemonInfo != nullptr, break, "Failed to create daemonInfo");
        daemonInfo->isDaemonBin = true;  // 同名同 pid 同 appUid, 仅 isDaemonBin 不同

        ret = GetTestCGroupFilePath(appInfo, "cgroup.procs", path, true);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);
        ret = GetTestCGroupFilePath(appInfo, "pids.fork_denied", denyPath, true);
        APPSPAWN_CHECK_ONLY_EXPER(ret == 0, break);
        content = AppSpawnCreateContent(APPSPAWN_SOCKET_NAME, path, sizeof(path), MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK_ONLY_EXPER(content != nullptr, break);

        // daemonbin ADD: 跳过记账, cgroup.procs 应保持无 pid
        ProcessMgrHookExecute(STAGE_SERVER_APP_ADD, content, daemonInfo);
        int found = CGroupFileHasPid(path, daemonInfo->pid);
        APPSPAWN_CHECK_ONLY_EXPER(found >= 0, break);
        EXPECT_EQ(found, 0);  // daemonbin 记录未写入 pid

        // agentbin ADD: 参与记账, cgroup.procs 应追加自身 pid
        ProcessMgrHookExecute(STAGE_SERVER_APP_ADD, content, appInfo);
        found = CGroupFileHasPid(path, appInfo->pid);
        APPSPAWN_CHECK_ONLY_EXPER(found >= 0, break);
        EXPECT_EQ(found, 1);  // agentbin 记录写入了 pid

        // daemonbin DIED: 跳过移除路径, fork_denied 应保持为空
        ProcessMgrHookExecute(STAGE_SERVER_APP_DIED, content, daemonInfo);
        char firstByte = 0;
        int n = ReadForkDeniedFirstByte(denyPath, firstByte);
        APPSPAWN_CHECK_ONLY_EXPER(n >= 0, break);
        EXPECT_EQ(n, 0);  // daemonbin 记录未触发 SetForkDenied

        // agentbin DIED: 走完整移除路径, SetForkDenied 应写入 "1"
        ProcessMgrHookExecute(STAGE_SERVER_APP_DIED, content, appInfo);
        n = ReadForkDeniedFirstByte(denyPath, firstByte);
        APPSPAWN_CHECK_ONLY_EXPER(n >= 0, break);
        EXPECT_EQ(n, 1);
        EXPECT_EQ(firstByte, '1');  // agentbin 记录触发 SetForkDenied
        ret = 0;
    } while (0);
    free(appInfo);
    free(daemonInfo);
    AppSpawnDestroyContent(content);
    LE_StopLoop(LE_GetDefaultLoop());
    LE_CloseLoop(LE_GetDefaultLoop());
    ASSERT_EQ(ret, 0);
}
}  // namespace OHOS
