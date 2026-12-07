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
#include <cerrno>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <chrono>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "appspawn_adapter.h"
#include "appspawn_client.h"
#include "appspawn_manager.h"
#include "appspawn_modulemgr.h"
#include "appspawn_server.h"
#include "appspawn_service.h"
#include "json_utils.h"
#include "parameter.h"
#include "securec.h"
#include "subspawn_manager.h"
#include "cJSON.h"

#include "app_spawn_stub.h"
#include "app_spawn_test_helper.h"

using namespace testing;
using namespace testing::ext;
using namespace OHOS;

namespace {
constexpr int ABSTRACT_SOCKET_BACKLOG = 8;
bool g_abstractAuthTest = false;
std::atomic<bool> g_abstractServerReady{false};
std::atomic<int> g_rejectedConnections{0};
LE_IncommingConnect g_realIncoming = nullptr;
char g_abstractSocketName[sizeof(sockaddr_un::sun_path)] = {};

int CheckSubspawnConnection(const LoopHandle loop, const TaskHandle server)
{
    auto *mgr = GetAppSpawnMgr();
    const RunMode savedMode = mgr->content.mode;
    mgr->content.mode = MODE_FOR_SUB_SPAWN;
    const int result = g_realIncoming(loop, server);
    mgr->content.mode = savedMode;
    if (result != 0) {
        g_rejectedConnections.fetch_add(1, std::memory_order_release);
    }
    return result;
}
} // namespace

extern "C" LE_STATUS __real_LE_CreateStreamServer(const LoopHandle loop, TaskHandle *task,
    const LE_StreamServerInfo *info);

extern "C" LE_STATUS __wrap_LE_CreateStreamServer(const LoopHandle loop, TaskHandle *task,
    const LE_StreamServerInfo *info)
{
    if (!g_abstractAuthTest) {
        return __real_LE_CreateStreamServer(loop, task, info);
    }
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return LE_FAILURE;
    }
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    const size_t length = strlen(g_abstractSocketName);
    if (memcpy_s(address.sun_path + 1, sizeof(address.sun_path) - 1, g_abstractSocketName, length) != EOK ||
        bind(fd, reinterpret_cast<sockaddr *>(&address), offsetof(sockaddr_un, sun_path) + 1 + length) != 0 ||
        listen(fd, ABSTRACT_SOCKET_BACKLOG) != 0) {
        close(fd);
        return LE_FAILURE;
    }
    LE_StreamServerInfo abstractInfo = *info;
    abstractInfo.socketId = fd;
    abstractInfo.baseInfo.flags = TASK_STREAM | TASK_SERVER;
    g_realIncoming = info->incommingConnect;
    abstractInfo.incommingConnect = CheckSubspawnConnection;
    const LE_STATUS result = __real_LE_CreateStreamServer(loop, task, &abstractInfo);
    if (result != 0) {
        close(fd);
    }
    g_abstractServerReady.store(result == 0, std::memory_order_release);
    return result;
}

namespace OHOS {
namespace {
constexpr int SUBSPAWN_CONCURRENT_CLIENT_COUNT = 8;
enum class SubspawnServiceCase {
    NO_SUBSPAWN_CASE,
    MATCHING_INSTANCE,
    DIFFERENT_BUNDLE,
    PENDING_CREATE,
    CONCURRENT_CREATE
};
struct SubspawnServiceScenario {
    SubspawnServiceCase kind = SubspawnServiceCase::NO_SUBSPAWN_CASE;
    std::atomic<bool> cleanup{false};
    std::atomic<bool> setupOk{false};
    std::atomic<bool> preserved{false};
    std::atomic<int> forkCalls{0};
    int createRequests = 0;
    AppSpawningCtx *firstCreate = nullptr; // Only the service loop accesses this pointer.
    AppSpawningCtx *pending = nullptr; // Only the service loop accesses this pointer.
};
std::atomic<SubspawnServiceScenario *> g_subspawnScenario{nullptr};
int ConfigureSubspawnServiceCase(AppSpawnMgr *mgr, AppSpawningCtx *property);
AppSpawnReqMsgHandle CreateSubspawnServiceRequest(const char *bundle, uid_t uid);
constexpr pid_t SUBSPAWN_FAKE_CREATED_PID = 1000000000; // Outside Linux pid_max; never a real process.
constexpr pid_t SUBSPAWN_OTHER_UID_PID = 123456781;
constexpr pid_t SUBSPAWN_MATCHING_PID = 123456782;
constexpr pid_t SUBSPAWN_DIFFERENT_BUNDLE_PID = 123456783;
constexpr uid_t SUBSPAWN_SERVICE_UID = 20010029;
constexpr char SUBSPAWN_SERVICE_BUNDLE[] = "com.example.subspawn.service";
constexpr char SUBSPAWN_SUPPORT_PARAMETER[] = "const.startup.appspawn_support_subspawn.enable";
} // namespace

extern "C" int __real_AppSpawnProcessMsg(AppSpawnContent *content, AppSpawnClient *client, pid_t *pid);

extern "C" int __wrap_AppSpawnProcessMsg(AppSpawnContent *content, AppSpawnClient *client, pid_t *pid)
{
    auto *scenario = g_subspawnScenario.load(std::memory_order_acquire);
    if (scenario == nullptr || scenario->kind != SubspawnServiceCase::CONCURRENT_CREATE) {
        return __real_AppSpawnProcessMsg(content, client, pid);
    }
    scenario->forkCalls.fetch_add(1, std::memory_order_release);
    if (scenario->firstCreate == nullptr) {
        scenario->firstCreate = reinterpret_cast<AppSpawningCtx *>(client);
    }
    *pid = SUBSPAWN_FAKE_CREATED_PID;
    return 0;
}

class AppSpawnServiceTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}
    void SetUp()
    {
        const TestInfo *info = UnitTest::GetInstance()->current_test_info();
        GTEST_LOG_(INFO) << info->test_suite_name() << "." << info->name() << " start";
        APPSPAWN_LOGI("%{public}s.%{public}s start", info->test_suite_name(), info->name());

        ASSERT_EQ(SetParameter(SUBSPAWN_SUPPORT_PARAMETER,
            strncmp(info->name(), "SubspawnCreate_", strlen("SubspawnCreate_")) == 0 ? "1" : ""), 0);
        g_abstractAuthTest = strcmp(info->name(), "OnConnection_002") == 0;
        g_abstractServerReady.store(false);
        g_rejectedConnections.store(0);
        ASSERT_GT(snprintf_s(g_abstractSocketName, sizeof(g_abstractSocketName),
            sizeof(g_abstractSocketName) - 1, "appspawn-ut-auth-%d", getpid()), 0);
        testServer = std::make_unique<OHOS::AppSpawnTestServer>("appspawn -mode appspawn");
        if (testServer != nullptr) {
            testServer->Start(nullptr);
        }
    }
    void TearDown()
    {
        if (g_subspawnScenario.load(std::memory_order_acquire) == &scenario_) {
            EXPECT_EQ(SetParameter(SUBSPAWN_SUPPORT_PARAMETER, "1"), 0);
            scenario_.cleanup.store(true, std::memory_order_release);
            AppSpawnClientHandle client = nullptr;
            if (AppSpawnClientInit(APPSPAWN_SERVER_NAME, &client) == 0) {
                auto request = CreateSubspawnServiceRequest(SUBSPAWN_SERVICE_BUNDLE, SUBSPAWN_SERVICE_UID);
                AppSpawnResult result = {};
                if (request != INVALID_REQ_HANDLE) {
                    EXPECT_EQ(AppSpawnClientSendMsg(client, request, &result), 0);
                    EXPECT_EQ(result.result, APPSPAWN_SUBSPAWN_INSTANCE_INVALID);
                    EXPECT_TRUE(scenario_.preserved.load(std::memory_order_acquire));
                } else {
                    ADD_FAILURE() << "Failed to build subspawn cleanup request";
                }
                AppSpawnClientDestroy(client);
            } else {
                ADD_FAILURE() << "Failed to create subspawn cleanup client";
            }
        }
        if (testServer != nullptr) {
            testServer->Stop();
        }
        EXPECT_EQ(SetParameter(SUBSPAWN_SUPPORT_PARAMETER, ""), 0);
        g_abstractAuthTest = false;
        if (g_subspawnScenario.load(std::memory_order_acquire) == &scenario_) {
            g_subspawnScenario.store(nullptr, std::memory_order_release);
        }

        const TestInfo *info = UnitTest::GetInstance()->current_test_info();
        GTEST_LOG_(INFO) << info->test_suite_name() << "." << info->name() << " end";
        APPSPAWN_LOGI("%{public}s.%{public}s end", info->test_suite_name(), info->name());
    }
public:
    bool ProbeServiceReady(AppSpawnClientHandle client)
    {
        auto request = testServer->CreateMsg(client, MSG_DUMP, 0);
        if (request == INVALID_REQ_HANDLE) {
            return false;
        }
        AppSpawnResult result = {};
        return AppSpawnClientSendMsg(client, request, &result) == 0 && result.result == 0;
    }

    bool ActivateSubspawnCase(SubspawnServiceCase kind)
    {
        // Register once; an inactive hook returns without changing any request.
        static const int registered =
            AddAppSpawnHook(STAGE_CREATE_SUBSPAWN_PRE_FORK, HOOK_PRIO_LOWEST, ConfigureSubspawnServiceCase);
        if (registered != 0) {
            return false;
        }
        scenario_.kind = kind;
        g_subspawnScenario.store(&scenario_, std::memory_order_release);
        return true;
    }

    int SubspawnForkCalls() const
    {
        return scenario_.forkCalls.load(std::memory_order_acquire);
    }

    bool SubspawnSetupSucceeded() const
    {
        return scenario_.setupOk.load(std::memory_order_acquire);
    }

    std::unique_ptr<OHOS::AppSpawnTestServer> testServer = nullptr;

private:
    SubspawnServiceScenario scenario_;
};

/**
 * @brief 向appspawn发送MSG_APP_SPAWN类型的消息
 * @note 预期结果：appspawn接收到请求消息，孵化应用进程
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_APP_SPAWN_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
            break, "Failed to send MSG_APP_SPAWN, ret %{public}d pid %{public}d", ret, result.pid);

        DumpSpawnStack(result.pid);
        ret = kill(result.pid, SIGKILL);
        APPSPAWN_CHECK(ret == 0, break, "unable to kill pid %{public}d, err %{public}d", result.pid, errno);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 通过多线程模拟多个客户端向appspawn发送MSG_APP_SPAWN类型的消息
 * @note 预期结果：appspawn接收到请求消息，逐个孵化应用进程
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_APP_SPAWN_002, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);

        auto sendMsg = [this, &ret](AppSpawnClientHandle clientHandle) {
            AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

            AppSpawnResult result = {};
            ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
            APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
                return, "Failed to send MSG_APP_SPAWN, ret %{public}d pid %{public}d", ret, result.pid);

            ret = kill(result.pid, SIGKILL);
            APPSPAWN_CHECK(ret == 0, return, "unable to kill pid %{public}d, err %{public}d", result.pid, errno);
        };
        std::thread thread1(sendMsg, clientHandle);
        std::thread thread2(sendMsg, clientHandle);
        std::thread thread3(sendMsg, clientHandle);
        std::thread thread4(sendMsg, clientHandle);
        std::thread thread5(sendMsg, clientHandle);
        thread1.join();
        thread2.join();
        thread3.join();
        thread4.join();
        thread5.join();
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief appspawn孵化的应用进程退出后，向appspawn发送MSG_GET_RENDER_TERMINATION_STATUS类型的消息
 * @note 预期结果：appspawn不支持处理该类型消息，不会根据消息中传入的pid去查询进程的退出状态
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_GET_RENDER_TERMINATION_STATUS_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
            break, "Failed to send MSG_APP_SPAWN, ret %{public}d pid %{public}d", ret, result.pid);

        ret = kill(result.pid, SIGKILL);
        APPSPAWN_CHECK(ret == 0, break, "unable to kill pid %{public}d, err %{public}d", result.pid, errno);

        ret = AppSpawnTerminateMsgCreate(result.pid, &reqHandle);   // MSG_GET_RENDER_TERMINATION_STATUS
        APPSPAWN_CHECK(ret == 0, break, "Failed to create termination msg %{public}s", APPSPAWN_SERVER_NAME);

        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.result == APPSPAWN_MSG_INVALID, ret = -1;
            break, "Failed to send MSG_GET_RENDER_TERMINATION_STATUS, ret %{public}d", ret);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 向appspawn发送MSG_SPAWN_NATIVE_PROCESS类型的消息
 * @note 预期结果：appspawn接收到请求消息，孵化native进程
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_SPAWN_NATIVE_PROCESS_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_SPAWN_NATIVE_PROCESS, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
            break, "Failed to send MSG_SPAWN_NATIVE_PROCESS, ret %{public}d pid %{public}d", ret, result.pid);

        ret = kill(result.pid, SIGKILL);
        APPSPAWN_CHECK(ret == 0, break, "unable to kill pid %{public}d, err %{public}d", result.pid, errno);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief appspawn孵化应用进程后，向appspawn发送MSG_DUMP类型的消息
 * @note 预期结果：appspawn接收到请求消息，dump打印出appQueue等信息
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_DUMP_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
            break, "Failed to send MSG_APP_SPAWN, ret %{public}d pid %{public}d", ret, result.pid);

        reqHandle = testServer->CreateMsg(clientHandle, MSG_DUMP, 0);
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send MSG_DUMP, ret %{public}d", ret);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 非开发者模式下，向appspawn发送MSG_BEGET_CMD类型的消息
 * @note 预期结果：非开发者模式下，appspawn不支持处理该类型消息，不会根据消息中传入的pid进入应用沙箱
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_BEGET_CMD_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    SetDeveloperMode(false);
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
            break, "Failed to send MSG_APP_SPAWN, ret %{public}d pid %{public}d", ret, result.pid);

        reqHandle = testServer->CreateMsg(clientHandle, MSG_BEGET_CMD, 0);
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_BEGETCTL_BOOT);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set msg flag 0x%{public}x", APP_FLAGS_BEGETCTL_BOOT);
        ret = AppSpawnReqMsgAddStringInfo(reqHandle, MSG_EXT_NAME_BEGET_PID, std::to_string(result.pid).c_str());
        APPSPAWN_CHECK(ret == 0, break, "Failed to add MSG_EXT_NAME_BEGET_PID %{public}d", result.pid);
        ret = AppSpawnReqMsgAddStringInfo(reqHandle, MSG_EXT_NAME_BEGET_PTY_NAME, "/dev/pts/1");
        APPSPAWN_CHECK(ret == 0, break, "Failed to add MSG_EXT_NAME_BEGET_PTY_NAME %{public}s", "/dev/pts/1");
    
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.result == APPSPAWN_DEBUG_MODE_NOT_SUPPORT, ret = -1;
            break, "Failed to send MSG_BEGET_CMD, ret %{public}d result %{public}d", ret, result.result);
    } while (0);

    SetDeveloperMode(true);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 向appspawn发送MSG_BEGET_SPAWNTIME类型的消息
 * @note 预期结果：appspawn接收到请求消息，获取appspawn启动时各hook执行的最小时间(result.result)和最大时间(result.pid)
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_BEGET_SPAWNTIME_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    int minAppspawnTime = 0;
    int maxAppspawnTime = APPSPAWN_MAX_TIME;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_BEGET_SPAWNTIME, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        minAppspawnTime = result.result;
        maxAppspawnTime = result.pid;
        APPSPAWN_CHECK(ret == 0, break, "Failed to send MSG_BEGET_SPAWNTIME, ret %{public}d", ret);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    EXPECT_GT(minAppspawnTime, 0);
    EXPECT_LT(maxAppspawnTime, APPSPAWN_MAX_TIME);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 向appspawn发送MSG_UPDATE_MOUNT_POINTS类型的消息
 * @note 预期结果：appspawn接收到请求消息，不做处理直接返回
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_UPDATE_MOUNT_POINTS_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_UPDATE_MOUNT_POINTS, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.result == 0, ret = -1;
            break, "Failed to send MSG_UPDATE_MOUNT_POINTS, ret %{public}d result %{public}d", ret, result.result);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 向appspawn发送MSG_RESTART_SPAWNER类型的消息
 * @note 预期结果：appspawn接收到请求消息，不做处理直接返回
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_RESTART_SPAWNER_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_RESTART_SPAWNER, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.result == 0, ret = -1;
            break, "Failed to send MSG_RESTART_SPAWNER, ret %{public}d result %{public}d", ret, result.result);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief appspawn孵化debuggable应用后，向appspawn发送MSG_DEVICE_DEBUG类型的消息
 * @note 预期结果：appspawn接收到请求消息，根据消息中传入的debuggable应用pid和signal杀死先前孵化的应用
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_DEVICE_DEBUG_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_DEBUGGABLE);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set msg flag 0x%{public}x", APP_FLAGS_DEBUGGABLE);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
            break, "Failed to send MSG_APP_SPAWN, ret %{public}d pid %{public}d", ret, result.pid);

        reqHandle = testServer->CreateMsg(clientHandle, MSG_DEVICE_DEBUG, 0);
        char buffer[256] = {0};
        ret = snprintf_s(buffer, sizeof(buffer), sizeof(buffer) - 1,
            "{ \"app\": %d, \"op\": \"kill\", \"args\": { \"signal\": 9 } }", result.pid);
        APPSPAWN_CHECK(ret > 0, ret = -1;
            break, "Failed to snprintf_s devicedebug extra info, err %{public}d", errno);
        ret = AppSpawnReqMsgAddStringInfo(reqHandle, "devicedebug", buffer);
        APPSPAWN_CHECK(ret == 0, break, "Failed to add devicedebug extra info %{public}s", buffer);
    
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send MSG_DEVICE_DEBUG, ret %{public}d", ret);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief appspawn孵化非debuggable应用后，向appspawn发送MSG_DEVICE_DEBUG类型的消息
 * @note 预期结果：appspawn接收到请求消息，但不支持向非debuggable应用发送signal
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_DEVICE_DEBUG_002, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
            break, "Failed to send MSG_APP_SPAWN, ret %{public}d pid %{public}d", ret, result.pid);

        reqHandle = testServer->CreateMsg(clientHandle, MSG_DEVICE_DEBUG, 0);
        char buffer[256] = {0};
        ret = snprintf_s(buffer, sizeof(buffer), sizeof(buffer) - 1,
            "{ \"app\": %d, \"op\": \"kill\", \"args\": { \"signal\": 9 } }", result.pid);
        APPSPAWN_CHECK(ret > 0, ret = -1;
            break, "Failed to snprintf_s devicedebug extra info, err %{public}d", errno);
        ret = AppSpawnReqMsgAddStringInfo(reqHandle, "devicedebug", buffer);
        APPSPAWN_CHECK(ret == 0, break, "Failed to add devicedebug extra info %{public}s", buffer);
    
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.result == APPSPAWN_DEVICEDEBUG_ERROR_APP_NOT_DEBUGGABLE, ret = -1;
            break, "Failed to send MSG_DEVICE_DEBUG, ret %{public}d result %{public}d", ret, result.result);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief appspawn孵化带debug沙箱的应用后，向appspawn发送MSG_UNINSTALL_DEBUG_HAP类型的消息
 * @note 预期结果：appspawn接收到请求消息，卸载掉指定用户下的所有debug沙箱
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_UNINSTALL_DEBUG_HAP_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);
        ret = AppSpawnReqMsgAddStringInfo(reqHandle, MSG_EXT_NAME_PROVISION_TYPE, "debug");
        APPSPAWN_CHECK(ret == 0, break, "Failed to add MSG_EXT_NAME_PROVISION_TYPE %{public}s", "debug");

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.pid > 0, ret = -1;
            break, "Failed to send MSG_APP_SPAWN, ret %{public}d pid %{public}d", ret, result.pid);

        reqHandle = testServer->CreateMsg(clientHandle, MSG_UNINSTALL_DEBUG_HAP, 0);
        ret = AppSpawnReqMsgAddStringInfo(reqHandle, MSG_EXT_NAME_USERID, "100");
        APPSPAWN_CHECK(ret == 0, break, "Failed to add MSG_EXT_NAME_USERID %{public}s", "100");
    
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.result == 0, ret = -1;
            break, "Failed to send MSG_UNINSTALL_DEBUG_HAP, ret %{public}d result %{public}d", ret, result.result);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 向appspawn发送MSG_LOCK_STATUS类型的消息
 * @note 预期结果：appspawn接收到请求消息，根据消息中的传入的解锁状态对lockstatus参数进行设值
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_LOCK_STATUS_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_LOCK_STATUS, 0);

        char lockstatus[8] = {0};
        ret = snprintf_s(lockstatus, sizeof(lockstatus), sizeof(lockstatus) - 1, "%u:%d", 100, 0);
        APPSPAWN_CHECK(ret > 0, ret = -1;
            break, "Failed to snprintf_s lockstatus extra info, err %{public}d", errno);
        ret = AppSpawnReqMsgAddStringInfo(reqHandle, "lockstatus", lockstatus);
        APPSPAWN_CHECK(ret == 0, break, "Failed to add lockstatus extra info %{public}s", lockstatus);
    
        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0 && result.result == 0, ret = -1;
            break, "Failed to send MSG_LOCK_STATUS, ret %{public}d result %{public}d", ret, result.result);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 向appspawn发送MAX_TYPE_INVALID类型的消息
 * @note 预期结果：不支持创建该类型消息，发送失败，appspawn接收不到该消息请求
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MAX_TYPE_INVALID_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MAX_TYPE_INVALID, 0);

        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == APPSPAWN_ARG_INVALID, break, "Failed to send MAX_TYPE_INVALID, ret %{public}d", ret);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, APPSPAWN_ARG_INVALID);
}

HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_001, TestSize.Level0)
{
    int ret = -1;
    int socketId = -1;
    // 没有tlv的消息，返回错误
    do {
        socketId = testServer->CreateSocket();
        APPSPAWN_CHECK(socketId >= 0, break, "Failed to create socket %{public}s", APPSPAWN_SERVER_NAME);

        std::vector<uint8_t> buffer(sizeof(AppSpawnResponseMsg));
        uint32_t msgLen = 0;
        ret = testServer->CreateSendMsg(buffer, MSG_APP_SPAWN, msgLen, {});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());

        int len = write(socketId, buffer.data(), msgLen);
        APPSPAWN_CHECK(len > 0, break, "Failed to send msg %{public}s", testServer->GetDefaultTestAppBundleName());
        // recv
        APPSPAWN_LOGV("Start recv ... ");
        len = read(socketId, buffer.data(), buffer.size());
        APPSPAWN_CHECK(len >= static_cast<int>(sizeof(AppSpawnResponseMsg)), ret = -1;
            break, "Failed to recv msg errno: %{public}d", errno);
        AppSpawnResponseMsg *respMsg = reinterpret_cast<AppSpawnResponseMsg *>(buffer.data());
        APPSPAWN_LOGV("Recv msg %{public}s result: %{public}d", respMsg->msgHdr.processName, respMsg->result.result);
        ret = respMsg->result.result;
    } while (0);
    if (socketId >= 0) {
        CloseClientSocket(socketId);
    }
    ASSERT_NE(ret, 0);
}

static int RecvMsg(int socketId, uint8_t *buffer, uint32_t buffSize)
{
    ssize_t rLen = TEMP_FAILURE_RETRY(read(socketId, buffer, buffSize));
    return static_cast<int>(rLen);
}

/**
 * @brief 消息不完整，断开连接
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_002, TestSize.Level0)
{
    int ret = 0;
    int socketId = -1;
    do {
        socketId = testServer->CreateSocket();
        APPSPAWN_CHECK(socketId >= 0, break, "Failed to create socket %{public}s", APPSPAWN_SERVER_NAME);

        std::vector<uint8_t> buffer(sizeof(AppSpawnResponseMsg));
        uint32_t msgLen = 0;
        ret = testServer->CreateSendMsg(buffer, MSG_APP_SPAWN, msgLen, {});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());

        int len = write(socketId, buffer.data(), msgLen - 10);  // 10
        APPSPAWN_CHECK(len > 0, break, "Failed to send msg %{public}s", testServer->GetDefaultTestAppBundleName());
        // recv timeout
        len = RecvMsg(socketId, buffer.data(), buffer.size());
        APPSPAWN_CHECK(len <= 0, break, "Failed to recv msg len: %{public}d", len);
    } while (0);
    if (socketId >= 0) {
        CloseClientSocket(socketId);
    }
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 测试异常tlv
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_003, TestSize.Level0)
{
    int ret = -1;
    int socketId = -1;
    do {
        socketId = testServer->CreateSocket();
        APPSPAWN_CHECK(socketId >= 0, break, "Failed to create socket %{public}s", APPSPAWN_SERVER_NAME);

        std::vector<uint8_t> buffer(sizeof(AppSpawnResponseMsg));
        uint32_t msgLen = 0;
        ret = testServer->CreateSendMsg(buffer, MSG_APP_SPAWN, msgLen, {});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());

        int len = write(socketId, buffer.data(), msgLen);
        APPSPAWN_CHECK(len > 0, break, "Failed to send msg %{public}s", testServer->GetDefaultTestAppBundleName());
        // recv
        len = RecvMsg(socketId, buffer.data(), buffer.size());
        APPSPAWN_CHECK(len >= static_cast<int>(sizeof(AppSpawnResponseMsg)), ret = -1;
            break, "Failed to recv msg %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnResponseMsg *respMsg = reinterpret_cast<AppSpawnResponseMsg *>(buffer.data());
        APPSPAWN_LOGV("Recv msg %{public}s result: %{public}d", respMsg->msgHdr.processName, respMsg->result.result);
        ret = respMsg->result.result == APPSPAWN_MSG_INVALID ? 0 : -1;
    } while (0);
    if (socketId >= 0) {
        CloseClientSocket(socketId);
    }
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 测试小包发送，随机获取发送大小，发送数据。消息20时，按33发送
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_004, TestSize.Level0)
{
    int ret = -1;
    int socketId = -1;
    do {
        socketId = testServer->CreateSocket();
        APPSPAWN_CHECK(socketId >= 0, break, "Failed to create socket %{public}s", APPSPAWN_SERVER_NAME);

        std::vector<uint8_t> buffer(1024, 0);  // 1024 1k
        uint32_t msgLen = 0;
        ret = testServer->CreateSendMsg(buffer, MSG_APP_SPAWN, msgLen, {AppSpawnTestHelper::AddBaseTlv});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());

        // 分片发送
        uint32_t sendStep = OHOS::AppSpawnTestHelper::GenRandom() % 70;  // 70 一次发送的字节数
        sendStep = (sendStep < 20) ? 33 : sendStep;                      // 20 33 一次发送的字节数
        APPSPAWN_LOGV("App_Spawn_Msg_004 msgLen %{public}u sendStep: %{public}u", msgLen, sendStep);
        uint32_t currIndex = 0;
        int len = 0;
        do {
            if ((currIndex + sendStep) > msgLen) {
                break;
            }
            len = write(socketId, buffer.data() + currIndex, sendStep);
            APPSPAWN_CHECK(len > 0, break, "Failed to send %{public}s", testServer->GetDefaultTestAppBundleName());
            usleep(2000);  // wait recv
            currIndex += sendStep;
        } while (1);
        APPSPAWN_CHECK(len > 0, break, "Failed to send %{public}s", testServer->GetDefaultTestAppBundleName());
        if (msgLen > currIndex) {
            len = write(socketId, buffer.data() + currIndex, msgLen - currIndex);
            APPSPAWN_CHECK(len > 0, break, "Failed to send %{public}s", testServer->GetDefaultTestAppBundleName());
        }

        // recv
        len = RecvMsg(socketId, buffer.data(), buffer.size());
        APPSPAWN_CHECK(len >= static_cast<int>(sizeof(AppSpawnResponseMsg)), ret = -1;
            break, "Failed to recv msg %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnResponseMsg *respMsg = reinterpret_cast<AppSpawnResponseMsg *>(buffer.data());
        APPSPAWN_LOGV("App_Spawn_Msg_004 recv msg %{public}s result: %{public}d",
            respMsg->msgHdr.processName, respMsg->result.result);
        ret = respMsg->result.result;
    } while (0);
    if (socketId >= 0) {
        CloseClientSocket(socketId);
    }
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 测试2个消息一起发送
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_005, TestSize.Level0)
{
    int ret = -1;
    int socketId = -1;
    do {
        socketId = testServer->CreateSocket();
        APPSPAWN_CHECK(socketId >= 0, break, "Failed to create socket %{public}s", APPSPAWN_SERVER_NAME);

        std::vector<uint8_t> buffer1(1024);  // 1024
        std::vector<uint8_t> buffer2(1024);  // 1024
        uint32_t msgLen1 = 0;
        uint32_t msgLen2 = 0;
        ret = testServer->CreateSendMsg(buffer1, MSG_APP_SPAWN, msgLen1, {AppSpawnTestHelper::AddBaseTlv});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());
        ret = testServer->CreateSendMsg(buffer2, MSG_APP_SPAWN, msgLen2, {AppSpawnTestHelper::AddBaseTlv});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());

        buffer1.insert(buffer1.begin() + msgLen1, buffer2.begin(), buffer2.end());
        int len = write(socketId, buffer1.data(), msgLen1 + msgLen2);
        APPSPAWN_CHECK(len > 0, break, "Failed to send msg %{public}s", testServer->GetDefaultTestAppBundleName());
        // recv
        sleep(2);
        len = RecvMsg(socketId, buffer2.data(), buffer2.size());
        APPSPAWN_CHECK(len >= static_cast<int>(sizeof(AppSpawnResponseMsg)), ret = -1;
            break, "Failed to recv msg %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnResponseMsg *respMsg = reinterpret_cast<AppSpawnResponseMsg *>(buffer2.data());
        APPSPAWN_LOGV("App_Spawn_Msg_005 Recv msg %{public}s result: %{public}d",
            respMsg->msgHdr.processName, respMsg->result.result);
        ret = respMsg->result.result;
        (void)RecvMsg(socketId, buffer2.data(), buffer2.size());
    } while (0);
    if (socketId >= 0) {
        CloseClientSocket(socketId);
    }
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 测试连续2个消息，spawn和dump 消息
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_006, TestSize.Level0)
{
    int ret = -1;
    int socketId = -1;
    do {
        socketId = testServer->CreateSocket();
        APPSPAWN_CHECK(socketId >= 0, break, "Failed to create socket %{public}s", APPSPAWN_SERVER_NAME);

        std::vector<uint8_t> buffer1(2 * 1024);  // 2 * 1024
        std::vector<uint8_t> buffer2(1024);  // 1024
        uint32_t msgLen1 = 0;
        uint32_t msgLen2 = 0;
        ret = testServer->CreateSendMsg(buffer1, MSG_APP_SPAWN, msgLen1, {AppSpawnTestHelper::AddBaseTlv});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());
        ret = testServer->CreateSendMsg(buffer2, MSG_DUMP, msgLen2, {});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());

        buffer1.insert(buffer1.begin() + msgLen1, buffer2.begin(), buffer2.end());
        int len = write(socketId, buffer1.data(), msgLen1 + msgLen2);
        APPSPAWN_CHECK(len > 0, break, "Failed to send msg %{public}s", testServer->GetDefaultTestAppBundleName());
        // recv
        len = RecvMsg(socketId, buffer2.data(), buffer2.size());
        APPSPAWN_CHECK(len >= static_cast<int>(sizeof(AppSpawnResponseMsg)), ret = -1;
            break, "Failed to recv msg %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnResponseMsg *respMsg = reinterpret_cast<AppSpawnResponseMsg *>(buffer2.data());
        APPSPAWN_LOGV("App_Spawn_Msg_006 recv msg %{public}s result: %{public}d",
            respMsg->msgHdr.processName, respMsg->result.result);
        ret = respMsg->result.result;
        (void)RecvMsg(socketId, buffer2.data(), buffer2.size());
    } while (0);
    if (socketId >= 0) {
        CloseClientSocket(socketId);
    }
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 测试连接中断
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_007, TestSize.Level0)
{
    int ret = -1;
    int socketId = -1;
    do {
        socketId = testServer->CreateSocket();
        APPSPAWN_CHECK(socketId >= 0, break, "Failed to create socket %{public}s", APPSPAWN_SERVER_NAME);
        std::vector<uint8_t> buffer(1024, 0);  // 1024 1k
        uint32_t msgLen = 0;
        ret = testServer->CreateSendMsg(buffer, MSG_APP_SPAWN, msgLen, {AppSpawnTestHelper::AddBaseTlv});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());

        int len = write(socketId, buffer.data(), msgLen);
        APPSPAWN_CHECK(len > 0, break, "Failed to send msg %{public}s", testServer->GetDefaultTestAppBundleName());
        // close socket
        APPSPAWN_LOGV("CloseClientSocket");
        CloseClientSocket(socketId);
        socketId = -1;
    } while (0);
    if (socketId >= 0) {
        CloseClientSocket(socketId);
    }
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 发送不完整报文，等待超时
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_008, TestSize.Level0)
{
    int ret = 0;
    int socketId = -1;
    do {
        socketId = testServer->CreateSocket();
        APPSPAWN_CHECK(socketId >= 0, break, "Failed to create socket %{public}s", APPSPAWN_SERVER_NAME);
        std::vector<uint8_t> buffer(1024, 0);  // 1024 1k
        uint32_t msgLen = 0;
        ret = testServer->CreateSendMsg(buffer, MSG_APP_SPAWN, msgLen, {AppSpawnTestHelper::AddBaseTlv});
        APPSPAWN_CHECK(ret == 0, break, "Failed to create msg %{public}s", testServer->GetDefaultTestAppBundleName());
        int len = write(socketId, buffer.data(), msgLen - 20);  // 20 test
        APPSPAWN_CHECK(len > 0, break, "Failed to send msg %{public}s", testServer->GetDefaultTestAppBundleName());
        // recv
        len = read(socketId, buffer.data(), buffer.size());  // timeout EAGAIN
        APPSPAWN_CHECK(len <= 0, ret = -1; break, "Can not receive timeout %{public}d", errno);
    } while (0);
    if (socketId >= 0) {
        CloseClientSocket(socketId);
    }
    ASSERT_EQ(ret, 0);
}

HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_009, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnResult result = {};
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_SPAWN_NATIVE_PROCESS, 0);

        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_NATIVEDEBUG);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_BUNDLE_RESOURCES);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_ACCESS_BUNDLE_DIR);

        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send msg %{public}d", ret);

        AppSpawnedProcess *app = GetSpawnedProcessByName(testServer->GetDefaultTestAppBundleName());
        ASSERT_NE(app, nullptr);

        AppSpawnReqMsgHandle reqHandle2;
        ret = AppSpawnReqMsgCreate(MSG_DEVICE_DEBUG, "devicedebug", &reqHandle2);
        cJSON *args = cJSON_CreateObject();
        ASSERT_NE(args, nullptr);
        cJSON_AddNumberToObject(args, "signal", 9);
        cJSON *root = cJSON_CreateObject();
        ASSERT_NE(root, nullptr);
        cJSON_AddNumberToObject(root, "app", app->pid);
        cJSON_AddStringToObject(root, "op", "kill");
        cJSON_AddItemToObject(root, "args", args);
        char *jsonString = cJSON_Print(root);
        cJSON_Delete(root);
        ret = AppSpawnReqMsgAddExtInfo(reqHandle2, "devicedebug", (uint8_t *)jsonString, strlen(jsonString) + 1);
        ASSERT_EQ(ret, 0);
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle2, &result);
        AppSpawnClientDestroy(clientHandle);
        free(jsonString);
        APPSPAWN_CHECK(ret == 0 && result.result == 0, break, "Failed to send msg ret:%{public}d, result:%{public}d",
            ret, result.result);
        ASSERT_EQ(kill(app->pid, SIGKILL), 0);
    } while (0);

    ASSERT_EQ(ret, 0);
    ASSERT_EQ(result.result, APPSPAWN_DEVICEDEBUG_ERROR_APP_NOT_DEBUGGABLE);
}

HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_010, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnResult result = {};
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_SPAWN_NATIVE_PROCESS, 0);

        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_DEBUGGABLE);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_NATIVEDEBUG);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_BUNDLE_RESOURCES);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_ACCESS_BUNDLE_DIR);

        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send msg %{public}d", ret);

        AppSpawnedProcess *app = GetSpawnedProcessByName(testServer->GetDefaultTestAppBundleName());
        ASSERT_NE(app, nullptr);

        AppSpawnReqMsgHandle reqHandle2;
        ret = AppSpawnReqMsgCreate(MSG_DEVICE_DEBUG, "devicedebug", &reqHandle2);
        cJSON *args = cJSON_CreateObject();
        ASSERT_NE(args, nullptr);
        cJSON_AddNumberToObject(args, "signal", 9);
        cJSON *root = cJSON_CreateObject();
        ASSERT_NE(root, nullptr);
        cJSON_AddNumberToObject(root, "app", app->pid);
        cJSON_AddStringToObject(root, "op", "kill");
        cJSON_AddItemToObject(root, "args", args);
        char *jsonString = cJSON_Print(root);
        cJSON_Delete(root);
        ret = AppSpawnReqMsgAddExtInfo(reqHandle2, "devicedebug", (uint8_t *)jsonString, strlen(jsonString) + 1);
        ASSERT_EQ(ret, 0);
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle2, &result);
        AppSpawnClientDestroy(clientHandle);
        free(jsonString);
        APPSPAWN_CHECK(ret == 0 && result.result == 0, break, "Failed to send msg ret:%{public}d, result:%{public}d",
            ret, result.result);
    } while (0);

    ASSERT_EQ(ret, 0);
    ASSERT_EQ(result.result, 0);
}

HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_011, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnResult result = {};
    do {
        int pipefd[2]; // 2 pipe fd
        char buffer[1024]; //1024 1k
        APPSPAWN_CHECK(pipe(pipefd) == 0, break, "Failed to pipe fd errno:%{public}d", errno);
        ret = SpawnListenFdSet(pipefd[0]);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_DEBUGGABLE);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_NATIVEDEBUG);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_BUNDLE_RESOURCES);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_ACCESS_BUNDLE_DIR);

        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send msg %{public}d", ret);
        AppSpawnClientDestroy(clientHandle);
        sleep(1); // wait child process stand up

        AppSpawnedProcess *app = GetSpawnedProcessByName(testServer->GetDefaultTestAppBundleName());
        ASSERT_NE(app, nullptr);
        char commamd[16]; // command len 16
        APPSPAWN_CHECK(sprintf_s(commamd, 16, "kill -9 %d", app->pid) > 0, break, "sprintf command unsuccess");
        system(commamd);

        bool isFind = false;
        int count = 0;
        while (count < 10) {
            if (read(pipefd[1], buffer, sizeof(buffer)) <= 0) {
                count++;
                continue;
            }
            if (strstr(buffer, std::to_string(app->pid).c_str()) != NULL) {
                isFind = true;
                break;
            }
            count++;
        }
        close(pipefd[0]);
        close(pipefd[1]);
        ASSERT_EQ(isFind, false);
        SpawnListenCloseSet();
    } while (0);
}

HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_012, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnResult result = {};
    do {
        int pipefd[2]; // 2 pipe fd
        char buffer[1024]; //1024 1k
        APPSPAWN_CHECK(pipe(pipefd) == 0, break, "Failed to pipe fd errno:%{public}d", errno);
        ret = SpawnListenFdSet(pipefd[1]);

        ret = AppSpawnClientInit(NATIVESPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_DEBUGGABLE);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_NATIVEDEBUG);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_BUNDLE_RESOURCES);
        AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_ACCESS_BUNDLE_DIR);

        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send msg %{public}d", ret);
        AppSpawnClientDestroy(clientHandle);
        sleep(1); // wait child process stand up

        AppSpawnedProcess *app = GetSpawnedProcessByName(testServer->GetDefaultTestAppBundleName());
        ASSERT_NE(app, nullptr);
        char commamd[16]; // command len 16
        APPSPAWN_CHECK(sprintf_s(commamd, 16, "kill -9 %d", app->pid) > 0, break, "sprintf command unsuccess");
        system(commamd);

        bool isFind = false;
        int count = 0;
        while (count < 10) {
            if (read(pipefd[0], buffer, sizeof(buffer)) <= 0) {
                count++;
                continue;
            }
            if (strstr(buffer, std::to_string(app->pid).c_str()) != NULL) {
                isFind = true;
                break;
            }
            count++;
        }
        close(pipefd[0]);
        close(pipefd[1]);
        ASSERT_EQ(isFind, true);
        SpawnListenCloseSet();
    } while (0);
}

/**
 * @brief 测试子进程退出时，nativespawn通过fd中发送子进程退出状态，发送失败
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_013, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnResult result = {};
    do {
        int pipefd[2]; // 2 pipe fd
        char buffer[1024]; // 1024 1k
        APPSPAWN_CHECK(pipe(pipefd) == 0, break, "Failed to pipe fd errno:%{public}d", errno);
        ret = NativeSpawnListenFdSet(pipefd[0]);

        ret = AppSpawnClientInit(NATIVESPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", NATIVESPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send msg %{public}d", ret);
        AppSpawnClientDestroy(clientHandle);
        sleep(1); // wait child process stand up

        AppSpawnedProcess *app = GetSpawnedProcessByName(testServer->GetDefaultTestAppBundleName());
        ASSERT_NE(app, nullptr);
        char commamd[16]; // command len 16
        APPSPAWN_CHECK(sprintf_s(commamd, 16, "kill -9 %d", app->pid) > 0, break, "sprintf command unsuccess");
        system(commamd);

        bool isFind = false;
        int count = 0;
        while (count < 10) {
            if (read(pipefd[1], buffer, sizeof(buffer)) <= 0) {
                count++;
                continue;
            }
            if (strstr(buffer, std::to_string(app->pid).c_str()) != NULL) {
                isFind = true;
                break;
            }
            count++;
        }
        close(pipefd[0]);
        close(pipefd[1]);
        ASSERT_EQ(isFind, false);
        NativeSpawnListenCloseSet();
    } while (0);
}

/**
 * @brief 测试子进程退出时，nativespawn通过fd中发送子进程退出状态，发送成功
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_Msg_014, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnResult result = {};
    do {
        int pipefd[2]; // 2 pipe fd
        char buffer[1024]; // 1024 1k
        APPSPAWN_CHECK(pipe(pipefd) == 0, break, "Failed to pipe fd errno:%{public}d", errno);
        ret = NativeSpawnListenFdSet(pipefd[1]);

        ret = AppSpawnClientInit(NATIVESPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", NATIVESPAWN_SERVER_NAME);
        AppSpawnReqMsgHandle reqHandle = testServer->CreateMsg(clientHandle, MSG_APP_SPAWN, 0);

        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send msg %{public}d", ret);
        AppSpawnClientDestroy(clientHandle);
        sleep(1); // wait child process stand up

        AppSpawnedProcess *app = GetSpawnedProcessByName(testServer->GetDefaultTestAppBundleName());
        ASSERT_NE(app, nullptr);
        char commamd[16]; // command len 16
        APPSPAWN_CHECK(sprintf_s(commamd, 16, "kill -9 %d", app->pid) > 0, break, "sprintf command unsuccess");
        system(commamd);

        bool isFind = false;
        int count = 0;
        while (count < 10) {
            if (read(pipefd[0], buffer, sizeof(buffer)) <= 0) {
                count++;
                continue;
            }
            if (strstr(buffer, std::to_string(app->pid).c_str()) != NULL) {
                isFind = true;
                break;
            }
            count++;
        }
        close(pipefd[0]);
        close(pipefd[1]);
        ASSERT_EQ(isFind, true);
        NativeSpawnListenCloseSet();
    } while (0);
}

/**
 * @brief 测试环境变量设置是否正确
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_InitCommonEnv_001, TestSize.Level0)
{
    char *env;

    InitCommonEnv();

    if (IsDeveloperModeOpen() == true) {
        env = getenv("HNP_PRIVATE_HOME");
        EXPECT_NE(env, nullptr);
        if (env != nullptr) {
            EXPECT_EQ(strcmp(env, "/data/app"), 0);
        }
        env = getenv("HNP_PUBLIC_HOME");
        EXPECT_NE(env, nullptr);
        if (env != nullptr) {
            EXPECT_EQ(strcmp(env, "/data/service/hnp"), 0);
        }
        env = getenv("PATH");
        EXPECT_NE(env, nullptr);
        if (env != nullptr) {
            EXPECT_NE(strstr(env, "/data/app/bin:/data/service/hnp/bin"), nullptr);
        }
    }
    env = getenv("HOME");
    EXPECT_NE(env, nullptr);
    if (env != nullptr) {
        EXPECT_EQ(strcmp(env, "/storage/Users/currentUser"), 0);
    }
    env = getenv("TMPDIR");
    EXPECT_NE(env, nullptr);
    if (env != nullptr) {
        EXPECT_EQ(strcmp(env, "/data/storage/el2/base/cache"), 0);
    }
    env = getenv("SHELL");
    EXPECT_NE(env, nullptr);
    if (env != nullptr) {
        EXPECT_EQ(strcmp(env, "/bin/sh"), 0);
    }
    env = getenv("PWD");
    EXPECT_NE(env, nullptr);
    if (env != nullptr) {
        EXPECT_EQ(strcmp(env, "/storage/Users/currentUser"), 0);
    }
}

/**
 * @brief 测试环境变量转换功能是否正常
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_ConvertEnvValue_001, TestSize.Level0)
{
    char outEnv[MAX_ENV_VALUE_LEN];

    outEnv[0] = 0;
    EXPECT_EQ(ConvertEnvValue("/path/to/lib", outEnv, MAX_ENV_VALUE_LEN), 0);
    EXPECT_EQ(strcmp(outEnv, "/path/to/lib"), 0);

    EXPECT_EQ(ConvertEnvValue("/path/to/lib/$ENV_TEST_VALUE", outEnv, MAX_ENV_VALUE_LEN), 0);
    EXPECT_EQ(strcmp(outEnv, "/path/to/lib/$ENV_TEST_VALUE"), 0);

    EXPECT_EQ(ConvertEnvValue("/path/to/lib/${ENV_TEST_VALUE", outEnv, MAX_ENV_VALUE_LEN), 0);
    EXPECT_EQ(strcmp(outEnv, "/path/to/lib/${ENV_TEST_VALUE"), 0);

    EXPECT_EQ(ConvertEnvValue("/path/to/lib/${", outEnv, MAX_ENV_VALUE_LEN), 0);
    EXPECT_EQ(strcmp(outEnv, "/path/to/lib/${"), 0);

    EXPECT_EQ(ConvertEnvValue("/path/to/lib/${ENV_TEST_VALUE}", outEnv, MAX_ENV_VALUE_LEN), 0);
    EXPECT_EQ(strcmp(outEnv, "/path/to/lib/"), 0);

    EXPECT_EQ(setenv("ENV_TEST_VALUE", "envtest", 1), 0);
    EXPECT_EQ(ConvertEnvValue("/path/to/lib/${ENV_TEST_VALUE}", outEnv, MAX_ENV_VALUE_LEN), 0);
    EXPECT_EQ(strcmp(outEnv, "/path/to/lib/envtest"), 0);
    EXPECT_EQ(unsetenv("ENV_TEST_VALUE"), 0);
}

/**
 * @brief 向appspawn发送MSG_LOAD_WEBLIB_IN_APPSPAWN类型的消息，传入任意包名
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_LOAD_WEBLIB_IN_APPSPAWN_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);

        AppSpawnReqMsgHandle reqHandle;
        ret = AppSpawnReqMsgCreate(MSG_LOAD_WEBLIB_IN_APPSPAWN, "com.example.myapplication", &reqHandle);
        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send MSG_LOAD_WEBLIB_IN_APPSPAWN, ret %{public}d", ret);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 向appspawn发送MSG_UNLOAD_WEBLIB_IN_APPSPAWN类型的消息，传入任意包名
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_MSG_UNLOAD_WEBLIB_IN_APPSPAWN_001, TestSize.Level0)
{
    int ret = 0;
    AppSpawnClientHandle clientHandle = nullptr;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client %{public}s", APPSPAWN_SERVER_NAME);

        AppSpawnReqMsgHandle reqHandle;
        ret = AppSpawnReqMsgCreate(MSG_UNLOAD_WEBLIB_IN_APPSPAWN, "com.example.myapplication", &reqHandle);
        AppSpawnResult result = {};
        ret = AppSpawnClientSendMsg(clientHandle, reqHandle, &result);
        APPSPAWN_CHECK(ret == 0, break, "Failed to send MSG_UNLOAD_WEBLIB_IN_APPSPAWN, ret %{public}d", ret);
    } while (0);

    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @brief 测试GetSpawnNameByRunMode
 *
 */
HWTEST_F(AppSpawnServiceTest, App_Spawn_GetSpawnNameByRunMode_001, TestSize.Level0)
{
    for (int i = 0; i <= MODE_INVALID; i++) {
        char *name = GetSpawnNameByRunMode((RunMode)i);
        ASSERT_NE(name, nullptr);
        if (i == MODE_FOR_APP_SPAWN || i == MODE_FOR_APP_COLD_RUN) {
            EXPECT_EQ(strcmp(name, APPSPAWN_SERVER_NAME), 0);
        } else if (i == MODE_FOR_NWEB_SPAWN || i == MODE_FOR_NWEB_COLD_RUN) {
            EXPECT_EQ(strcmp(name, NWEBSPAWN_SERVER_NAME), 0);
        } else if (i == MODE_FOR_HYBRID_SPAWN || i == MODE_FOR_HYBRID_COLD_RUN) {
            EXPECT_EQ(strcmp(name, HYBRIDSPAWN_SERVER_NAME), 0);
        } else if (i == MODE_FOR_NATIVE_SPAWN || i == MODE_FOR_NATIVE_COLD_RUN) {
            EXPECT_EQ(strcmp(name, NATIVESPAWN_SERVER_NAME), 0);
        } else if (i == MODE_FOR_CJAPP_SPAWN || i == MODE_FOR_CJAPP_COLD_RUN) {
            EXPECT_EQ(strcmp(name, CJAPPSPAWN_SERVER_NAME), 0);
        } else {
            EXPECT_EQ(strcmp(name, ""), 0);
        }
    }
}

class AppSpawnSingleThreadTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}
    void SetUp() {}
    void TearDown() {}
};

HWTEST_F(AppSpawnSingleThreadTest, AppSpawnSingleThreadCheck_001, TestSize.Level0)
{
    CheckSingleThread(APPSPAWN_SERVER_NAME);
    SUCCEED();
}

HWTEST_F(AppSpawnSingleThreadTest, AppSpawnSingleThreadCheck_002, TestSize.Level0)
{
    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        std::thread t([]() { while (true) { sleep(1); } });
        t.detach();
        CheckSingleThread(APPSPAWN_SERVER_NAME);
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

HWTEST_F(AppSpawnServiceTest, SubspawnEarlyParseRejectsInvalidBootstrapArguments, TestSize.Level0)
{
    char program[] = "subspawn";
    char modeOption[] = "-mode";
    char mode[] = "subspawn";
    char fdOption[] = "-subspawn-fds";
    char wrongOption[] = "-fds";
    char *argv[] = {program, modeOption, mode, wrongOption, nullptr};
    EXPECT_EQ(SubspawnEarlyParse(4, argv), -1);
    EXPECT_EQ(SubspawnEarlyParse(5, argv), -1);
    argv[3] = fdOption;
    const std::string length = std::to_string(sizeof(AppSpawnMsg));
    const std::string uid = std::to_string(getuid());
    const std::string suffix = ":" + length + ":" + uid;
    std::string arguments[] = {
        "-1:4:5" + suffix,
        "4294967296:4:5" + suffix,
        "3,4:5" + suffix,
        "3:4:5" + suffix + ":0",
        "2147483648:4:5" + suffix,
        "3:3:5" + suffix,
        "3:4:5:0:" + uid,
        "3:4:5:" + std::to_string(MAX_MSG_TOTAL_LENGTH) + ":" + uid,
        "3:4:5:" + length + ":0",
        "3:4:5:" + length + ":" + std::to_string(getuid() == 1 ? 2 : 1),
    };
    for (auto &argument : arguments) {
        SCOPED_TRACE(argument);
        argv[4] = &argument[0];
        EXPECT_EQ(SubspawnEarlyParse(5, argv), -1);
    }
}

namespace {

AppSpawnReqMsgHandle CreateSubspawnServiceRequest(const char *bundle, uid_t uid)
{
    AppSpawnReqMsgHandle request = INVALID_REQ_HANDLE;
    if (AppSpawnReqMsgCreate(MSG_SUBSPAWN_CREATE, bundle, &request) != 0) {
        return INVALID_REQ_HANDLE;
    }
    AppDacInfo dac = {};
    dac.uid = uid;
    dac.gid = uid;
    if (AppSpawnReqMsgSetBundleInfo(request, 0, bundle) != 0 ||
        AppSpawnReqMsgSetAppDomainInfo(request, 0, "normal") != 0 ||
        AppSpawnReqMsgSetAppAccessToken(request, 0x12345678) != 0 || AppSpawnReqMsgSetAppDacInfo(request, &dac) != 0) {
        AppSpawnReqMsgFree(request);
        return INVALID_REQ_HANDLE;
    }
    return request;
}

bool CleanupPendingSubspawnCase(AppSpawnMgr *mgr, SubspawnServiceScenario *scenario)
{
    bool found = false;
    for (ListNode *node = mgr->appSpawnQueue.next; node != &mgr->appSpawnQueue; node = node->next) {
        if (ListEntry(node, AppSpawningCtx, node) == scenario->pending) {
            found = true;
            break;
        }
    }
    const bool preserved = found && scenario->pending->state == APP_STATE_SPAWNING;
    if (found) {
        DeleteAppSpawningCtx(scenario->pending);
    }
    scenario->pending = nullptr;
    return preserved;
}

bool CleanupSubspawnServiceCase(AppSpawnMgr *mgr, SubspawnServiceScenario *scenario)
{
    if (scenario->kind == SubspawnServiceCase::PENDING_CREATE) {
        return CleanupPendingSubspawnCase(mgr, scenario);
    }
    if (scenario->kind == SubspawnServiceCase::CONCURRENT_CREATE) {
        auto *process = GetSubspawnProcess(SUBSPAWN_FAKE_CREATED_PID);
        const bool preserved = process != nullptr && OH_ListGetCnt(&mgr->subspawnQueue) == 1;
        if (process != nullptr) {
            TerminateSpawnedProcess(process);
        }
        return preserved;
    }
    const bool matching = scenario->kind == SubspawnServiceCase::MATCHING_INSTANCE;
    const pid_t first = matching ? SUBSPAWN_OTHER_UID_PID : SUBSPAWN_DIFFERENT_BUNDLE_PID;
    const pid_t last = matching ? SUBSPAWN_MATCHING_PID : first;
    bool preserved = true;
    for (pid_t pid = first; pid <= last; ++pid) {
        auto *process = GetSubspawnProcess(pid);
        preserved = preserved && process != nullptr;
        if (process != nullptr) {
            TerminateSpawnedProcess(process);
        }
    }
    return preserved;
}

int SetupSubspawnServiceCase(SubspawnServiceScenario *scenario)
{
    if (scenario->kind == SubspawnServiceCase::CONCURRENT_CREATE) {
        scenario->setupOk.store(true, std::memory_order_release);
        return 0;
    }
    if (scenario->kind == SubspawnServiceCase::PENDING_CREATE) {
        auto request = CreateSubspawnServiceRequest(SUBSPAWN_SERVICE_BUNDLE, SUBSPAWN_SERVICE_UID);
        if (request == INVALID_REQ_HANDLE) {
            return APPSPAWN_SYSTEM_ERROR;
        }
        AppSpawnTestHelper helper;
        scenario->pending = helper.GetAppProperty(nullptr, request);
        if (scenario->pending == nullptr) {
            return APPSPAWN_SYSTEM_ERROR;
        }
        scenario->pending->state = APP_STATE_SPAWNING;
    } else {
        const bool matching = scenario->kind == SubspawnServiceCase::MATCHING_INSTANCE;
        const pid_t pid = matching ? SUBSPAWN_OTHER_UID_PID : SUBSPAWN_DIFFERENT_BUNDLE_PID;
        auto *process = AddSubspawnProcess(pid, "com.example.other", 0, false, 0);
        if (process == nullptr) {
            return APPSPAWN_SYSTEM_ERROR;
        }
        process->uid = matching ? SUBSPAWN_SERVICE_UID + 1 : SUBSPAWN_SERVICE_UID;
        if (matching) {
            process = AddSubspawnProcess(SUBSPAWN_MATCHING_PID, SUBSPAWN_SERVICE_BUNDLE, 0, false, 0);
            if (process == nullptr) {
                return APPSPAWN_SYSTEM_ERROR;
            }
            process->uid = SUBSPAWN_SERVICE_UID;
        }
    }
    scenario->setupOk.store(true, std::memory_order_release);
    return 0;
}

int ConfigureSubspawnServiceCase(AppSpawnMgr *mgr, AppSpawningCtx *property)
{
    (void)property;
    auto *scenario = g_subspawnScenario.load(std::memory_order_acquire);
    if (scenario == nullptr) {
        return 0;
    }
    if (scenario->cleanup.load(std::memory_order_acquire)) {
        const bool preserved = CleanupSubspawnServiceCase(mgr, scenario);
        scenario->preserved.store(preserved, std::memory_order_release);
        // Stop before fork; AbortSpawnAndCleanup still runs on the ordinary service path.
        return APPSPAWN_SUBSPAWN_INSTANCE_INVALID;
    }
    if (scenario->kind == SubspawnServiceCase::CONCURRENT_CREATE &&
        ++scenario->createRequests == SUBSPAWN_CONCURRENT_CLIENT_COUNT) {
        // Keep the first request pending until every competing request has reached the real reuse check.
        if (scenario->firstCreate == nullptr) {
            return APPSPAWN_SYSTEM_ERROR;
        }
        const int result = 0;
        if (write(scenario->firstCreate->forkCtx.fd[1], &result, sizeof(result)) != sizeof(result)) {
            return APPSPAWN_SYSTEM_ERROR;
        }
    }
    return scenario->setupOk.load(std::memory_order_acquire) ? 0 : SetupSubspawnServiceCase(scenario);
}
} // namespace

/*
 * @tc.name: SubspawnCreate_001
 * @tc.desc: Real client/server CREATE reuses the matching instance and skips another UID's record.
 * @tc.type: FUNC
 * @tc.require: issue2268
 */
HWTEST_F(AppSpawnServiceTest, SubspawnCreate_001, TestSize.Level1)
{
    AppSpawnClientHandle handle = nullptr;
    ASSERT_EQ(AppSpawnClientInit(APPSPAWN_SERVER_NAME, &handle), 0);
    std::unique_ptr<void, decltype(&AppSpawnClientDestroy)> client(handle, AppSpawnClientDestroy);
    ASSERT_TRUE(ProbeServiceReady(client.get()));
    ASSERT_TRUE(ActivateSubspawnCase(SubspawnServiceCase::MATCHING_INSTANCE));
    auto request = CreateSubspawnServiceRequest(SUBSPAWN_SERVICE_BUNDLE, SUBSPAWN_SERVICE_UID);
    ASSERT_NE(request, INVALID_REQ_HANDLE);
    AppSpawnResult result = {};
    EXPECT_EQ(AppSpawnClientSendMsg(client.get(), request, &result), 0);
    EXPECT_EQ(result.result, 0);
    EXPECT_EQ(result.pid, SUBSPAWN_MATCHING_PID);
    EXPECT_TRUE(SubspawnSetupSucceeded());
}

/*
 * @tc.name: SubspawnCreate_002
 * @tc.desc: Real CREATE rejects a UID already associated with a different bundle without removing the instance.
 * @tc.type: SECU
 * @tc.require: issue2268
 */
HWTEST_F(AppSpawnServiceTest, SubspawnCreate_002, TestSize.Level2)
{
    AppSpawnClientHandle handle = nullptr;
    ASSERT_EQ(AppSpawnClientInit(APPSPAWN_SERVER_NAME, &handle), 0);
    std::unique_ptr<void, decltype(&AppSpawnClientDestroy)> client(handle, AppSpawnClientDestroy);
    ASSERT_TRUE(ProbeServiceReady(client.get()));
    ASSERT_TRUE(ActivateSubspawnCase(SubspawnServiceCase::DIFFERENT_BUNDLE));
    auto request = CreateSubspawnServiceRequest(SUBSPAWN_SERVICE_BUNDLE, SUBSPAWN_SERVICE_UID);
    ASSERT_NE(request, INVALID_REQ_HANDLE);
    AppSpawnResult result = {};
    EXPECT_EQ(AppSpawnClientSendMsg(client.get(), request, &result), 0);
    EXPECT_EQ(result.result, APPSPAWN_SUBSPAWN_INSTANCE_INVALID);
    EXPECT_EQ(result.pid, 0);
    EXPECT_TRUE(SubspawnSetupSucceeded());
}

/*
 * @tc.name: SubspawnCreate_003
 * @tc.desc: Real CREATE refuses a second request for the UID while creation is already pending.
 * @tc.type: SECU
 * @tc.require: issue2268
 */
HWTEST_F(AppSpawnServiceTest, SubspawnCreate_003, TestSize.Level2)
{
    AppSpawnClientHandle handle = nullptr;
    ASSERT_EQ(AppSpawnClientInit(APPSPAWN_SERVER_NAME, &handle), 0);
    std::unique_ptr<void, decltype(&AppSpawnClientDestroy)> client(handle, AppSpawnClientDestroy);
    ASSERT_TRUE(ProbeServiceReady(client.get()));
    ASSERT_TRUE(ActivateSubspawnCase(SubspawnServiceCase::PENDING_CREATE));
    auto request = CreateSubspawnServiceRequest(SUBSPAWN_SERVICE_BUNDLE, SUBSPAWN_SERVICE_UID);
    ASSERT_NE(request, INVALID_REQ_HANDLE);
    AppSpawnResult result = {};
    EXPECT_EQ(AppSpawnClientSendMsg(client.get(), request, &result), 0);
    EXPECT_EQ(result.result, APPSPAWN_SUBSPAWN_INSTANCE_INVALID);
    EXPECT_EQ(result.pid, 0);
    EXPECT_TRUE(SubspawnSetupSucceeded());
}

namespace {
using SubspawnTestClient = std::unique_ptr<AppSpawnReqMsgMgr, decltype(&free)>;
constexpr uint32_t CONCURRENT_CLIENT_TIMEOUT_SECONDS = 2;

bool InitConcurrentClients(SubspawnTestClient *clients)
{
    size_t initialized = 0;
    for (size_t index = 0; index < SUBSPAWN_CONCURRENT_CLIENT_COUNT; ++index) {
        auto *allocated = static_cast<AppSpawnReqMsgMgr *>(calloc(1, sizeof(AppSpawnReqMsgMgr) + RECV_BLOCK_LEN));
        if (allocated == nullptr) {
            for (size_t i = 0; i < initialized; ++i) {
                pthread_mutex_destroy(&clients[i]->mutex);
            }
            return false;
        }
        auto &client = clients[index];
        client.reset(allocated);
        client->type = CLIENT_FOR_APPSPAWN;
        client->timeout = CONCURRENT_CLIENT_TIMEOUT_SECONDS;
        client->maxRetryCount = MAX_RETRY_SEND_COUNT;
        client->msgNextId = 1;
        client->socketId = -1;
        OH_ListInit(&client->recvBlock.node);
        client->recvBlock.blockSize = RECV_BLOCK_LEN;
        if (pthread_mutex_init(&client->mutex, nullptr) != 0) {
            for (size_t i = 0; i < initialized; ++i) {
                pthread_mutex_destroy(&clients[i]->mutex);
            }
            return false;
        }
        ++initialized;
    }
    return true;
}

void SendConcurrentRequests(SubspawnTestClient (&clients)[SUBSPAWN_CONCURRENT_CLIENT_COUNT],
    AppSpawnResult (&results)[SUBSPAWN_CONCURRENT_CLIENT_COUNT],
    int (&transport)[SUBSPAWN_CONCURRENT_CLIENT_COUNT])
{
    constexpr size_t clientCount = SUBSPAWN_CONCURRENT_CLIENT_COUNT;
    std::atomic<size_t> waiting{0};
    std::atomic<bool> start{false};
    std::thread workers[clientCount];
    for (size_t i = 0; i < clientCount; ++i) {
        workers[i] = std::thread([i, &clients, &waiting, &start, &results, &transport]() {
            auto request = CreateSubspawnServiceRequest(SUBSPAWN_SERVICE_BUNDLE, SUBSPAWN_SERVICE_UID);
            waiting.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            transport[i] = request == INVALID_REQ_HANDLE ? -1 :
                AppSpawnClientSendMsg(clients[i].get(), request, &results[i]);
        });
    }
    while (waiting.load(std::memory_order_acquire) != clientCount) {
        std::this_thread::yield();
    }
    start.store(true, std::memory_order_release);
    for (size_t i = 0; i < clientCount; ++i) {
        workers[i].join();
        if (clients[i]->socketId >= 0) {
            close(clients[i]->socketId);
        }
        pthread_mutex_destroy(&clients[i]->mutex);
    }
}
} // namespace

/*
 * @tc.name: SubspawnCreate_004
 * @tc.desc: Concurrent CREATE clients reuse the same existing instance without creating duplicates.
 * @tc.type: RELI
 * @tc.require: issue2268
 */
HWTEST_F(AppSpawnServiceTest, SubspawnCreate_004, TestSize.Level2)
{
    AppSpawnClientHandle probe = nullptr;
    ASSERT_EQ(AppSpawnClientInit(APPSPAWN_SERVER_NAME, &probe), 0);
    const bool ready = ProbeServiceReady(probe);
    AppSpawnClientDestroy(probe);
    ASSERT_TRUE(ready);
    ASSERT_TRUE(ActivateSubspawnCase(SubspawnServiceCase::MATCHING_INSTANCE));
    constexpr size_t clientCount = SUBSPAWN_CONCURRENT_CLIENT_COUNT;
    // Public Init returns a singleton; give each sender its own socket and mutex.
    SubspawnTestClient clients[clientCount] = {
        {nullptr, free}, {nullptr, free}, {nullptr, free}, {nullptr, free},
        {nullptr, free}, {nullptr, free}, {nullptr, free}, {nullptr, free}};
    ASSERT_TRUE(InitConcurrentClients(clients));
    AppSpawnResult results[clientCount] = {};
    int transport[clientCount] = {};
    SendConcurrentRequests(clients, results, transport);
    for (size_t i = 0; i < clientCount; ++i) {
        EXPECT_EQ(transport[i], 0);
        EXPECT_EQ(results[i].result, 0);
        EXPECT_EQ(results[i].pid, SUBSPAWN_MATCHING_PID);
    }
    EXPECT_TRUE(SubspawnSetupSucceeded());
}

namespace {
constexpr int CREDENTIAL_CHANGE_FAILED = 10;
constexpr int UNTRUSTED_CONNECT_FAILED = 11;
constexpr char UNTRUSTED_CONNECTION_ACCEPTED = 12;
constexpr int UNTRUSTED_CONNECTION_TIMEOUT_MS = 3000;

[[noreturn]] void ConnectUntrustedClient(uid_t uid, const sockaddr_un &address, socklen_t addressLength,
    int (&report)[2])
{
    close(report[0]);
    // These calls are intentionally not the setresuid/setresgid stubs used by spawning tests.
    if (setregid(uid, uid) != 0 || setreuid(uid, uid) != 0) {
        _exit(CREDENTIAL_CHANGE_FAILED);
    }
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<const sockaddr *>(&address), addressLength) != 0) {
        _exit(UNTRUSTED_CONNECT_FAILED);
    }
    pollfd event = {fd, POLLIN | POLLHUP, 0};
    const int ready = poll(&event, 1, UNTRUSTED_CONNECTION_TIMEOUT_MS);
    char byte;
    const ssize_t received = ready > 0 ? recv(fd, &byte, 1, MSG_DONTWAIT) : 1;
    const bool rejected = ready > 0 && (received == 0 || (received < 0 && errno == ECONNRESET));
    close(fd);
    const char outcome = rejected ? 0 : UNTRUSTED_CONNECTION_ACCEPTED;
    (void)write(report[1], &outcome, sizeof(outcome));
    close(report[1]);
    _exit(outcome);
}
} // namespace

/*
 * @tc.name: OnConnection_002
 * @tc.desc: Real untrusted UID connections to an abstract socket are closed by production SO_PEERCRED checks.
 * @tc.type: SECU
 * @tc.require: issue2268
 */
HWTEST_F(AppSpawnServiceTest, OnConnection_002, TestSize.Level2)
{
    if (geteuid() != 0) {
        GTEST_SKIP() << "Changing child credentials requires a root device test runner";
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!g_abstractServerReady.load(std::memory_order_acquire) &&
        std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    ASSERT_TRUE(g_abstractServerReady.load(std::memory_order_acquire));
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    const size_t length = strlen(g_abstractSocketName);
    ASSERT_EQ(memcpy_s(address.sun_path + 1, sizeof(address.sun_path) - 1, g_abstractSocketName, length), EOK);
    const socklen_t addressLength = offsetof(sockaddr_un, sun_path) + 1 + length;
    for (uid_t uid : {2000U, SUBSPAWN_SERVICE_UID}) {
        int report[2];
        ASSERT_EQ(pipe(report), 0);
        const pid_t child = fork();
        if (child < 0) {
            close(report[0]);
            close(report[1]);
            FAIL() << "Failed to fork credential connector";
        }
        if (child == 0) {
            ConnectUntrustedClient(uid, address, addressLength, report);
        }
        close(report[1]);
        pollfd event = {report[0], POLLIN | POLLHUP, 0};
        const int readable = poll(&event, 1, 5000);
        char outcome = -1;
        const ssize_t received = readable > 0 ? read(report[0], &outcome, 1) : -1;
        close(report[0]);
        if (readable <= 0) {
            kill(child, SIGKILL);
        }
        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
        EXPECT_TRUE(waited == child || (waited < 0 && errno == ECHILD));
        EXPECT_EQ(received, 1);
        EXPECT_EQ(outcome, 0);
    }
    EXPECT_EQ(g_rejectedConnections.load(std::memory_order_acquire), 2);
}

/*
 * @tc.name: SubspawnCreate_005
 * @tc.desc: Eight concurrent first CREATE requests perform one fork; seven pending duplicates are rejected.
 * @tc.type: RELI
 * @tc.require: issue2268
 */
HWTEST_F(AppSpawnServiceTest, SubspawnCreate_005, TestSize.Level2)
{
    AppSpawnClientHandle probe = nullptr;
    ASSERT_EQ(AppSpawnClientInit(APPSPAWN_SERVER_NAME, &probe), 0);
    const bool ready = ProbeServiceReady(probe);
    AppSpawnClientDestroy(probe);
    ASSERT_TRUE(ready);
    ASSERT_TRUE(ActivateSubspawnCase(SubspawnServiceCase::CONCURRENT_CREATE));
    constexpr size_t clientCount = SUBSPAWN_CONCURRENT_CLIENT_COUNT;
    // Public Init returns a singleton; give each sender its own socket and mutex.
    SubspawnTestClient clients[clientCount] = {
        {nullptr, free}, {nullptr, free}, {nullptr, free}, {nullptr, free},
        {nullptr, free}, {nullptr, free}, {nullptr, free}, {nullptr, free}};
    ASSERT_TRUE(InitConcurrentClients(clients));
    AppSpawnResult results[clientCount] = {};
    int transport[clientCount] = {};
    SendConcurrentRequests(clients, results, transport);
    int succeeded = 0;
    int refused = 0;
    for (size_t i = 0; i < clientCount; ++i) {
        EXPECT_EQ(transport[i], 0);
        if (results[i].result == 0) {
            ++succeeded;
            EXPECT_EQ(results[i].pid, SUBSPAWN_FAKE_CREATED_PID);
        } else {
            ++refused;
            EXPECT_EQ(results[i].result, APPSPAWN_SUBSPAWN_INSTANCE_INVALID);
            EXPECT_EQ(results[i].pid, 0);
        }
    }
    EXPECT_TRUE(SubspawnSetupSucceeded());
    EXPECT_EQ(succeeded, 1);
    EXPECT_EQ(refused, 7);
    EXPECT_EQ(SubspawnForkCalls(), 1);
}

/*
 * @tc.name: SubspawnCreate_006
 * @tc.desc: Empty, disabled and invalid CCM values reject CREATE before the pre-fork hook.
 * @tc.type: FUNC
 * @tc.require: issue2268
 */
HWTEST_F(AppSpawnServiceTest, SubspawnCreate_006, TestSize.Level2)
{
    AppSpawnClientHandle handle = nullptr;
    ASSERT_EQ(AppSpawnClientInit(APPSPAWN_SERVER_NAME, &handle), 0);
    std::unique_ptr<void, decltype(&AppSpawnClientDestroy)> client(handle, AppSpawnClientDestroy);
    ASSERT_TRUE(ProbeServiceReady(client.get()));
    ASSERT_TRUE(ActivateSubspawnCase(SubspawnServiceCase::MATCHING_INSTANCE));
    for (const char *value : {"", "0", "true", "01", "2"}) {
        SCOPED_TRACE(value);
        ASSERT_EQ(SetParameter(SUBSPAWN_SUPPORT_PARAMETER, value), 0);
        auto request = CreateSubspawnServiceRequest(SUBSPAWN_SERVICE_BUNDLE, SUBSPAWN_SERVICE_UID);
        ASSERT_NE(request, INVALID_REQ_HANDLE);
        AppSpawnResult result = {};
        EXPECT_EQ(AppSpawnClientSendMsg(client.get(), request, &result), 0);
        EXPECT_EQ(result.result, APPSPAWN_SUBSPAWN_INSTANCE_INVALID);
        EXPECT_EQ(result.pid, 0);
        EXPECT_FALSE(SubspawnSetupSucceeded());
        EXPECT_EQ(SubspawnForkCalls(), 0);
    }
    ASSERT_EQ(SetParameter(SUBSPAWN_SUPPORT_PARAMETER, "1"), 0);
    auto request = CreateSubspawnServiceRequest(SUBSPAWN_SERVICE_BUNDLE, SUBSPAWN_SERVICE_UID);
    ASSERT_NE(request, INVALID_REQ_HANDLE);
    AppSpawnResult result = {};
    EXPECT_EQ(AppSpawnClientSendMsg(client.get(), request, &result), 0);
    EXPECT_EQ(result.result, 0);
    EXPECT_EQ(result.pid, SUBSPAWN_MATCHING_PID);
    EXPECT_TRUE(SubspawnSetupSucceeded());
}

}  // namespace OHOS
