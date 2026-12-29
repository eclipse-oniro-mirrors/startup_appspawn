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
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <limits.h>

#include "appspawn_adapter.h"
#include "appspawn_hook.h"
#include "appspawn_msg.h"
#include "appspawn_manager.h"
#include "appspawn_service.h"
#include "appspawn_utils.h"
#include "app_spawn_test_helper.h"
#include "appspawn_client.h"
#include "parameter.h"
#include "spawn_policy.h"
#include "spawn_primitives.h"

using namespace testing;
using namespace testing::ext;
using namespace OHOS;

static int g_notifyResToParentCount = 0;
void NotifyResToParent(AppSpawnContent *content, AppSpawnClient *client, int result)
{
    (void)content;
    (void)client;
    (void)result;
    g_notifyResToParentCount++;
}

namespace {
static AppSpawnTestHelper g_testHelper;
static const char *DAEMON_BIN_LIBS_DIR = "/data/storage/el1/bundle/libs";
#if defined(__aarch64__)
static const char *DAEMON_BIN_ABI = "arm64";
#elif defined(__x86_64__)
static const char *DAEMON_BIN_ABI = "x86_64";
#else
static const char *DAEMON_BIN_ABI = "arm";
#endif
static const char *VALID_BIN_NAME = "daemon_ut_bin";
static const char *AGENT_BIN_NAME = "agent_ut_bin";
static const char *AGENT_BIN_INSTALLS_NAME = "agent_ut_bin_installs";  // installs 属主用例专用，避免与属主拒绝用例共用文件

static const char *INVALID_RELATIVE_PATH = "relative/path";
static const char *NON_WHITELISTED_PATH = "/system/bin/appspawn";
static const char *TEST_EXT_NAME_OWNER = "owner";

static const char *DAEMON_REAL_BUNDLE_ROOT = "/data/app/el1/bundle/public";
static const char *TEST_BUNDLE_NAME = "com.test.daemon";

static const uint32_t TEST_DAC_ID = 20010029;   // 合法的测试 app uid/gid 占位值
static const uid_t TEST_INSTALLS_UID = 3060;    // installs：service-bin exec 文件可信属主白名单的非 root 成员

static const mode_t TEST_DIR_MODE = 0750;      // 测试目录权限：属主 rwx、属组 r-x
static const mode_t TEST_BIN_MODE = 0750;      // daemon bin 权限：需含 x 位以通过白名单校验

static std::string g_libsDir;             // /data/storage/el1/bundle/libs/<abi>
static std::string g_validBinPath;        // 沙箱视图下的 daemon bin（子进程门禁校验）
static std::string g_realValidBinPath;    // 真实安装路径下的同一文件（父进程校验）
static std::string g_dotdotPath;          // 同目录下、含 ".." 的越权路径
static bool g_validBinReady = false;      // 满足白名单（root 属主 / 普通文件 / x 位）
static bool g_validBinExecable = false;   // 本进程 access(X_OK) 通过（SELinux 也需放行）

static bool PrepareAgentBinFile(const std::string &path, uid_t owner)
{
    int fd = open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, TEST_BIN_MODE);
    if (fd < 0) {
        GTEST_LOG_(WARNING) << "create agent bin " << path << " failed, errno " << errno;
        return false;
    }
    const char content[] = "#!/bin/sh\nexit 0\n";
    ssize_t writeLen = write(fd, content, sizeof(content) - 1);
    (void)close(fd);
    if (writeLen != static_cast<ssize_t>(sizeof(content) - 1) || chmod(path.c_str(), TEST_BIN_MODE) != 0 ||
        chown(path.c_str(), owner, owner) != 0) {
        GTEST_LOG_(WARNING) << "prepare agent bin " << path << " failed, errno " << errno;
        (void)unlink(path.c_str());
        return false;
    }
    struct stat fileStat = {};
    if (lstat(path.c_str(), &fileStat) != 0 || !S_ISREG(fileStat.st_mode) ||
        fileStat.st_uid != owner || (fileStat.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0) {
        GTEST_LOG_(WARNING) << "agent bin " << path << " owner/mode check failed";
        (void)unlink(path.c_str());
        return false;
    }
    return true;
}

static bool AddAgentBinMsgInfo(AppSpawnReqMsgHandle reqHandle, const std::string &binPath)
{
    // agentbin carries no selinux field: its domain is resolved by the regular
    // app flow from the standard TLVs (TLV_DOMAIN_INFO is mandatory for all).
    int ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_AGENT_BIN);
    if (ret != 0) {
        return false;
    }
    ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
        reinterpret_cast<const uint8_t *>(binPath.c_str()), binPath.size());
    return ret == 0;
}

static bool AddNativeBinMsgInfo(AppSpawnReqMsgHandle reqHandle, const std::string &binPath)
{
    // nativebin behaves as agentbin for now: no selinux field, dedicated kind flag
    int ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_NATIVE_BIN);
    if (ret != 0) {
        return false;
    }
    ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
        reinterpret_cast<const uint8_t *>(binPath.c_str()), binPath.size());
    return ret == 0;
}

// 前置声明：AddDaemonStandardTlvs 定义位于本文件下方（带默认参数），servicebin
// 构造 helper 在其之前引用，故先声明（默认参数保留在声明处，定义不再重复）
static bool AddDaemonStandardTlvs(AppSpawnReqMsgHandle reqHandle, const char *bundleName,
    uint32_t gidCount = 1, bool withDaemonBinFlag = true, uint32_t appUid = 0);

static bool BuildServiceBinLabelProperty(int kindFlag, bool debuggable,
    AppSpawnClientHandle &clientHandle, AppSpawningCtx *&property)
{
    // 统一构造 servicebin spawn 请求：kind flag（-1 不设）+ 可选 debuggable + bin path TLV
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
    if (ret != 0) {
        GTEST_LOG_(WARNING) << "init client failed, ret " << ret;
        return false;
    }
    ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
    if (ret != 0) {
        GTEST_LOG_(WARNING) << "create msg failed, ret " << ret;
        return false;
    }
    if (!AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false)) {
        GTEST_LOG_(WARNING) << "add standard tlvs failed";
        return false;
    }
    if (kindFlag >= 0) {
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, static_cast<AppFlagsIndex>(kindFlag));
        if (ret != 0) {
            GTEST_LOG_(WARNING) << "set kind flag failed, ret " << ret;
            return false;
        }
    }
    if (debuggable) {
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_DEBUGGABLE);
        if (ret != 0) {
            GTEST_LOG_(WARNING) << "set debuggable flag failed, ret " << ret;
            return false;
        }
    }
    ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
        reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), g_validBinPath.size());
    if (ret != 0) {
        GTEST_LOG_(WARNING) << "add bin path ext info failed, ret " << ret;
        return false;
    }
    property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
    if (property == nullptr) {
        GTEST_LOG_(WARNING) << "get property failed";
        return false;
    }
    return true;
}

static bool MakeDirIfAbsent(const std::string &dir)
{
    struct stat dirStat = {};
    if (stat(dir.c_str(), &dirStat) == 0) {
        return S_ISDIR(dirStat.st_mode);
    }
    return mkdir(dir.c_str(), TEST_DIR_MODE) == 0 || errno == EEXIST;
}

static bool PrepareValidDaemonBin()
{
    g_libsDir = std::string(DAEMON_BIN_LIBS_DIR) + "/" + DAEMON_BIN_ABI;
    g_validBinPath = g_libsDir + "/" + VALID_BIN_NAME;
    // 前缀检查会先放行 ".../libs/<abi>/"，再由 '..' 检查拒绝，用于覆盖越权分支
    g_dotdotPath = g_libsDir + "/../evil_daemon";
    g_realValidBinPath = std::string(DAEMON_REAL_BUNDLE_ROOT) + "/" + TEST_BUNDLE_NAME +
        "/libs/" + DAEMON_BIN_ABI + "/" + VALID_BIN_NAME;

    if (!MakeDirIfAbsent(DAEMON_BIN_LIBS_DIR) || !MakeDirIfAbsent(g_libsDir)) {
        GTEST_LOG_(WARNING) << "daemon bin dir " << g_libsDir << " not ready, errno " << errno;
        return false;
    }
    int fd = open(g_validBinPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC, TEST_BIN_MODE);
    if (fd < 0) {
        GTEST_LOG_(WARNING) << "create " << g_validBinPath << " failed, errno " << errno;
        return false;
    }
    const char content[] = "#!/bin/sh\nexit 0\n";
    ssize_t writeLen = write(fd, content, sizeof(content) - 1);
    (void)close(fd);
    if (writeLen != static_cast<ssize_t>(sizeof(content) - 1) || chmod(g_validBinPath.c_str(), TEST_BIN_MODE) != 0) {
        GTEST_LOG_(WARNING) << "prepare " << g_validBinPath << " failed, errno " << errno;
        return false;
    }
    // 白名单要求 root 属主 + 至少一个 x 位；非 root 环境无法满足，相关用例跳过
    struct stat fileStat = {};
    if (lstat(g_validBinPath.c_str(), &fileStat) != 0 || !S_ISREG(fileStat.st_mode) ||
        fileStat.st_uid != 0 || (fileStat.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0) {
        GTEST_LOG_(WARNING) << "daemon bin " << g_validBinPath << " not whitelist-compliant";
        return false;
    }
    g_validBinExecable = access(g_validBinPath.c_str(), X_OK) == 0;

    // 父进程校验用的真实安装路径：逐级补目录后与沙箱路径共享同一 inode
    const std::string bundleDir = std::string(DAEMON_REAL_BUNDLE_ROOT) + "/" + TEST_BUNDLE_NAME;
    const std::string realLibsDir = bundleDir + "/libs/" + DAEMON_BIN_ABI;
    if (!MakeDirIfAbsent(DAEMON_REAL_BUNDLE_ROOT) || !MakeDirIfAbsent(bundleDir) ||
        !MakeDirIfAbsent(bundleDir + "/libs") || !MakeDirIfAbsent(realLibsDir)) {
        GTEST_LOG_(WARNING) << "real daemon bin dir " << realLibsDir << " not ready, errno " << errno;
        return false;
    }
    if (link(g_validBinPath.c_str(), g_realValidBinPath.c_str()) != 0 && errno != EEXIST) {
        GTEST_LOG_(WARNING) << "link " << g_realValidBinPath << " failed, errno " << errno;
        return false;
    }
    return true;
}

static void RemoveValidDaemonBin()
{
    if (!g_validBinPath.empty()) {
        (void)unlink(g_validBinPath.c_str());
    }
    if (!g_realValidBinPath.empty()) {
        (void)unlink(g_realValidBinPath.c_str());
    }
}

static bool AddDaemonStandardTlvs(AppSpawnReqMsgHandle reqHandle, const char *bundleName,
    uint32_t gidCount, bool withDaemonBinFlag, uint32_t appUid)
{
    APPSPAWN_CHECK(reqHandle != 0 && bundleName != nullptr, return false, "Invalid param for daemon tlvs");
    AppDacInfo dacInfo = {};
    // daemon 的 DAC 值当前不被改写（仍以 appspawn 自身身份运行），这里只需填合法 app uid 占位，
    // SetAppUidGid 对 uid/gid 有 >= MIN_VALID_APP_UID 的校验，填 0 会在该步被判非法。
    dacInfo.uid = TEST_DAC_ID;
    dacInfo.gid = TEST_DAC_ID;
    // appUid 是归属用户的真实应用 uid（agentbin 解锁预检按 appUid/UID_BASE 推导 userId 并查询
    // startup.appspawn.lockstatus_<userId>）；0 表示 account 0（预检特例：视为已解锁）。
    dacInfo.appUid = appUid;
    // gidCount 传 0 用于构造"空补充组表"的非法报文
    dacInfo.gidCount = gidCount;
    if (gidCount > 0) {
        dacInfo.gidTable[0] = TEST_DAC_ID;
    }
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetBundleInfo(reqHandle, 100, bundleName) == 0, return false);
    // daemon 与 app 一致，token 类型必须是 TOKEN_HAP（已确认）：AccessTokenIDInner 位布局为
    // uniqueID[0:19] | type[27:28] | version[29:31]，0x20003039 = version1 + HAP + uniqueID 12345。
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppAccessToken(reqHandle, 0x20003039) == 0, return false);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppDomainInfo(reqHandle, 1, "system_core") == 0, return false);
    APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppDacInfo(reqHandle, &dacInfo) == 0, return false);
    if (withDaemonBinFlag) {
        APPSPAWN_CHECK_ONLY_EXPER(AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_DAEMON_BIN) == 0,
            return false);
    }
    return true;
}
}  // namespace

class AppSpawnDaemonSpawnTest : public testing::Test {
public:
    static void SetUpTestCase()
    {
        previousNoShareFs_ = IsNoShareFsEnable();
        SetNoShareFsEnable(true);
        g_validBinReady = PrepareValidDaemonBin();
    };
    static void TearDownTestCase()
    {
        RemoveValidDaemonBin();
        SetNoShareFsEnable(previousNoShareFs_);
    };
    void SetUp()
    {
        g_testHelper.SetProcessName("com.test.daemon");
    }
    void TearDown() {};

private:
    static inline bool previousNoShareFs_ = false;
};

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_MissingBinPath_001
 * @tc.desc: AC-1.3 - daemon request missing daemon_bin_path ext → APPSPAWN_MSG_INVALID
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_MissingBinPath_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");
        APPSPAWN_CHECK(property->message != nullptr, break, "message is null");

        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_InvalidBinPath_001
 * @tc.desc: AC-1.4 - daemon_bin_path not absolute → APPSPAWN_MSG_INVALID
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_InvalidBinPath_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(INVALID_RELATIVE_PATH), strlen(INVALID_RELATIVE_PATH));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add ext info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_InvalidBinPath_002
 * @tc.desc: AC-1.4 - daemon_bin_path contains '..' → 通用报文层放行（'..' 由子进程 PRE_RELY 门禁拒绝）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_InvalidBinPath_002, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_dotdotPath.c_str()), strlen(g_dotdotPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add ext info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, 0);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_InvalidBinPath_003
 * @tc.desc: AC-1.4 - daemon_bin_path too long (>= PATH_MAX) → 父进程 APPSPAWN_MSG_INVALID
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_InvalidBinPath_003, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        char tooLongPath[PATH_MAX + 10];
        memset(tooLongPath, '/', PATH_MAX + 5);
        tooLongPath[0] = '/';
        tooLongPath[PATH_MAX + 5] = '\0';

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(tooLongPath), strlen(tooLongPath));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add ext info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        // 父进程做字符串级校验：绝对路径 + 白名单根/本机 ABI
        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_ValidBinPath_001
 * @tc.desc: AC-1.1 - daemon request with valid daemon_bin_path → CheckAppSpawnMsg returns 0
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_ResolvePolicy_App_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        reqHandle = g_testHelper.CreateMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        const SpawnPolicy *pl = ResolvePolicy(property);
        APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
        EXPECT_EQ(GetServiceBinKind(property->message), SERVICE_BIN_KIND_NONE);  // 普通请求无 kind
        EXPECT_EQ(pl->kind, SERVICE_BIN_KIND_NONE);
        EXPECT_STREQ(pl->name, "app");
        EXPECT_EQ(pl->uidFrom, POLICY_SRC_TLV_DAC);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_ResolvePolicy_DaemonOwned_001
 * @tc.desc: AC-1.1 - ResolvePolicy for MSG_SPAWN_SERVICE_BIN with owner → "daemon-owned" policy
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_ResolvePolicy_DaemonOwned_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add bin path");

        const char *owner = "test_owner";
        ret = AppSpawnReqMsgAddExtInfo(reqHandle, TEST_EXT_NAME_OWNER,
            reinterpret_cast<const uint8_t *>(owner), strlen(owner));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add owner");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        const SpawnPolicy *pl = ResolvePolicy(property);
        APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
        EXPECT_EQ(GetServiceBinKind(property->message), SERVICE_BIN_KIND_DAEMON);
        EXPECT_EQ(pl->kind, SERVICE_BIN_KIND_DAEMON);  // 分派按 kind 字段绑定
        EXPECT_STREQ(pl->name, "daemon-owned");
        EXPECT_EQ(pl->uidFrom, POLICY_SRC_FIXED);
        EXPECT_EQ(pl->uid, 0);
        EXPECT_EQ(pl->gid, 0);
        EXPECT_EQ(pl->capsFrom, POLICY_SRC_SUDO);
        EXPECT_EQ(pl->execFrom, POLICY_SRC_EXT_BIN_PATH);
        EXPECT_EQ(pl->processNameFrom, POLICY_SRC_EXT_BIN_PATH);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_ResolvePolicy_DaemonSystem_001
 * @tc.desc: AC-1.2 - ResolvePolicy for MSG_SPAWN_SERVICE_BIN without owner → daemon profile（单一 daemon 策略）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_ResolvePolicy_DaemonSystem_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add bin path");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        // 无 owner ext → 仍走 daemon profile（当前 daemon 策略只有一个）
        const SpawnPolicy *pl = ResolvePolicy(property);
        APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
        EXPECT_STREQ(pl->name, "daemon-owned");
        EXPECT_EQ(pl->uidFrom, POLICY_SRC_FIXED);
        EXPECT_EQ(pl->gidFrom, POLICY_SRC_FIXED);
        EXPECT_EQ(pl->uid, 0);
        EXPECT_EQ(pl->gid, 0);
        EXPECT_EQ(pl->capsFrom, POLICY_SRC_SUDO);
        EXPECT_EQ(pl->selinuxFrom, POLICY_SRC_SELINUX_SUDO);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_AgentBin_ResolvePolicy_001
 * @tc.desc: ResolvePolicy for agentbin（MSG_SPAWN_SERVICE_BIN 且 APP_FLAGS_AGENT_BIN）
 *           → agentbin 档：execv 目标文件属主固定校验 0/3060（与
 *           daemon-owned 同口径，由 servicebin adapter 统一执行，无表内档位）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_ResolvePolicy_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create agent bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddAgentBinMsgInfo(reqHandle, g_validBinPath), break, "Failed to add agent bin info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        const SpawnPolicy *pl = ResolvePolicy(property);
        APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
        EXPECT_EQ(GetServiceBinKind(property->message), SERVICE_BIN_KIND_AGENT);
        EXPECT_EQ(pl->kind, SERVICE_BIN_KIND_AGENT);  // 分派按 kind 字段绑定
        EXPECT_STREQ(pl->name, "agentbin");
        EXPECT_EQ(pl->uidFrom, POLICY_SRC_TLV_DAC);
        EXPECT_EQ(pl->execFrom, POLICY_SRC_EXT_BIN_PATH);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_NativeBin_ResolvePolicy_001
 * @tc.desc: ResolvePolicy for nativebin（MSG_SPAWN_SERVICE_BIN 且 APP_FLAGS_NATIVE_BIN）
 *           → nativebin 档：行为暂与 agentbin 完全一致（同一 TLV 身份与 exec 目标、
 *           暂共用信任属主白名单），仅 kind flag 独立
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_NativeBin_ResolvePolicy_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create native bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddNativeBinMsgInfo(reqHandle, g_validBinPath), break, "Failed to add native bin info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        const SpawnPolicy *pl = ResolvePolicy(property);
        APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
        EXPECT_TRUE(IsNativeBinMsg(property->message));
        EXPECT_FALSE(IsAgentBinMsg(property->message));  // flag 位独立，不与 agent 重叠
        EXPECT_EQ(GetServiceBinKind(property->message), SERVICE_BIN_KIND_NATIVE);
        EXPECT_EQ(pl->kind, SERVICE_BIN_KIND_NATIVE);  // 分派按 kind 字段绑定
        EXPECT_STREQ(pl->name, "nativebin");
        EXPECT_EQ(pl->uidFrom, POLICY_SRC_TLV_DAC);
        EXPECT_EQ(pl->execFrom, POLICY_SRC_EXT_BIN_PATH);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_ResolvePolicy_NullCtx_001
 * @tc.desc: ResolvePolicy 对 NULL ctx 回退 app 策略，永不为 NULL
 * @tc.type: FUNC
 * @tc.level: Level1
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_ResolvePolicy_NullCtx_001, TestSize.Level0)
{
    const SpawnPolicy *pl = ResolvePolicy(nullptr);
    EXPECT_NE(pl, nullptr);
    EXPECT_STREQ(pl->name, "app");
    EXPECT_EQ(pl->uidFrom, POLICY_SRC_TLV_DAC);
}

/**
 * @tc.name: App_Spawn_Daemon_SetProcessName_FromMsg_001
 * @tc.desc: daemon 进程名直接取报文头 processName（服务端不再按 daemon_bin_path 派生）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_SetProcessName_FromMsg_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    char longName[128] = {0};
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;  // 隔离其它用例遗留的全局 mgr 模式
        mgr->content.longProcName = longName;
        mgr->content.longProcNameLen = sizeof(longName);

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        // 调用方在创建报文时给定进程名，服务端不再覆盖
        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, "test_daemon", &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        SetPrctlResult(0);  // prctl stub 默认返回 -1，会让 SetProcessName 直接返回 errno
        ret = SetProcessName(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_STREQ(longName, "test_daemon");

        ret = 0;
    } while (0);
    SetPrctlResult(-1);  // 恢复 stub 默认值，避免影响其它用例
    mgr->content.longProcName = nullptr;
    mgr->content.longProcNameLen = 0;
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_NotInWhitelist_001
 * @tc.desc: F-1 - daemon_bin_path outside whitelist → 父进程 APPSPAWN_MSG_INVALID
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_NotInWhitelist_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(NON_WHITELISTED_PATH), strlen(NON_WHITELISTED_PATH));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add ext info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        // 父进程做字符串级校验：绝对路径 + 白名单根/本机 ABI
        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_MsgFlagsTlv_001
 * @tc.desc: daemon 与 app 报文同构：同样携带 TLV_MSG_FLAGS（默认全 0），差异只在 ext TLV
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_MsgFlagsTlv_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        EXPECT_NE(property->message->tlvOffset[TLV_MSG_FLAGS], INVALID_OFFSET);
        AppSpawnMsgFlags *msgFlags = (AppSpawnMsgFlags *)GetAppSpawnMsgInfo(property->message, TLV_MSG_FLAGS);
        ASSERT_NE(msgFlags, nullptr);
        const uint32_t daemonFlagIndex = APP_FLAGS_DAEMON_BIN / 32;
        const uint32_t daemonFlagMask = 1u << (APP_FLAGS_DAEMON_BIN % 32);
        for (uint32_t index = 0; index < msgFlags->count; index++) {
            uint32_t expected = (index == daemonFlagIndex) ? daemonFlagMask : 0u;
            EXPECT_EQ(msgFlags->flags[index], expected);
        }
        EXPECT_NE(CheckAppSpawnMsgFlag(property->message, TLV_MSG_FLAGS, APP_FLAGS_DAEMON_BIN), 0);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_ValidBinPath_001
 * @tc.desc: AC-1.1 - whitelisted root-owned bin without app flags → CheckAppSpawnMsg returns 0
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_ValidBinPath_001, TestSize.Level0)
{
    if (!g_validBinReady) {
        GTEST_SKIP() << g_validBinPath << " not prepared, skip whitelist path check";
    }
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add ext info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        int checkRet = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(checkRet, 0);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_EmptyGidTable_001
 * @tc.desc: daemon 报文 gidCount == 0（空补充组表）→ APPSPAWN_MSG_INVALID：
 *           子进程 setgroups 用报文里的表，空表等价于清空 appspawn 的补充组，必须在入口拒绝
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_EmptyGidTable_001, TestSize.Level0)
{
    if (!g_validBinReady) {
        GTEST_SKIP() << g_validBinPath << " not prepared, skip empty gid table check";
    }
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 0),
            break, "Failed to add standard tlvs with empty gid table");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add ext info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        int checkRet = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(checkRet, APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_SetAppFlagTlv_001
 * @tc.desc: daemon 报文与 app 同构、同样带 TLV_MSG_FLAGS，AppSpawnReqMsgSetAppFlag 对 daemon 报文可正常置位
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_SetAppFlagTlv_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_DEBUGGABLE);
        EXPECT_EQ(ret, 0);

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");
        EXPECT_NE(CheckAppMsgFlagsSet(property, APP_FLAGS_DEBUGGABLE), 0);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CapMaskTest_001
 * @tc.desc: P0-3 - 64 位 capability 掩码位判断不得回绕（CAP_TO_MASK 只取低 5 位）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CapMaskTest_001, TestSize.Level0)
{
    const uint64_t sudoMask = 0x3fffffffffULL;
    // 0~37 位置位
    EXPECT_TRUE(SpawnCapMaskTest(sudoMask, 0));
    EXPECT_TRUE(SpawnCapMaskTest(sudoMask, 31));
    EXPECT_TRUE(SpawnCapMaskTest(sudoMask, 32));
    EXPECT_TRUE(SpawnCapMaskTest(sudoMask, 37));
    // 38 位及以上未置位（旧实现在这里会因低 5 位回绕误判为置位）
    EXPECT_FALSE(SpawnCapMaskTest(sudoMask, 38));
    EXPECT_FALSE(SpawnCapMaskTest(sudoMask, 40));
    EXPECT_FALSE(SpawnCapMaskTest(sudoMask, 41));
    EXPECT_FALSE(SpawnCapMaskTest(sudoMask, 63));
    // 边界
    EXPECT_TRUE(SpawnCapMaskTest(0x8000000000000000ULL, 63));
    EXPECT_FALSE(SpawnCapMaskTest(0x8000000000000000ULL, 31));
    EXPECT_FALSE(SpawnCapMaskTest(sudoMask, 64));
    EXPECT_FALSE(SpawnCapMaskTest(0, 0));
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_DacTlvAllowed_001
 * @tc.desc: daemon 报文携带 DAC TLV 入口不拒绝、入口也不改写（覆盖由 MSG_DECODE 的服务端 hook 负责）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_DacTlvAllowed_001, TestSize.Level0)
{
    if (!g_validBinReady) {
        GTEST_SKIP() << g_validBinPath << " not prepared, skip daemon msg check";
    }
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add bin path");

        // 混入 app 语义的 DAC TLV：入口不拦截
        APPSPAWN_CHECK(g_testHelper.AddDacInfo(reqHandle) == 0, break, "Failed to add dac info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, 0);

        // 入口不改写 DAC；当前实现也没有 MSG_DECODE 阶段的 DAC 覆盖，客户端传入的 uid/gid 原样保留
        AppSpawnMsgDacInfo *dacInfo = reinterpret_cast<AppSpawnMsgDacInfo *>(
            GetAppProperty(property, TLV_DAC_INFO));
        APPSPAWN_CHECK(dacInfo != nullptr, break, "no dac info");
        EXPECT_NE(dacInfo->uid, 0u);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_ExtAllowed_001
 * @tc.desc: AC-1.7 - daemon 报文携带未登记 ext（AppEnv）不再入口拒绝
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_ExtAllowed_001, TestSize.Level0)
{
    if (!g_validBinReady) {
        GTEST_SKIP() << g_validBinPath << " not prepared, skip daemon msg check";
    }
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add bin path");

        const char *anyExt = "{}";
        ret = AppSpawnReqMsgAddExtInfo(reqHandle, "AppEnv",
            reinterpret_cast<const uint8_t *>(anyExt), strlen(anyExt));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add arbitrary ext");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, 0);  // daemon 入口只校验通道与 bin path，任意 ext 不在入口拦截

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_EmptyProcessName_Rejected_001
 * @tc.desc: 服务端不再派生 daemon 进程名，processName 为空直接拒绝
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_EmptyProcessName_Rejected_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add bin path");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        property->message->msgHeader.processName[0] = '\0';
        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, APPSPAWN_MSG_INVALID);  // 进程名由调用方提供，空名不受理

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_PrepareDaemonExec_RevalidateOnly_001
 * @tc.desc: P0-1 - CheckServiceBinExecTarget 与 PrepareServiceBinExec 只做校验、都不写结果通道；
 *           成功回写由 AppSpawnServiceBinRunTarget 在 execv 前调用 ClearEnvAndReturnSuccess 完成
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_PrepareDaemonExec_RevalidateOnly_001, TestSize.Level0)
{
    if (!g_validBinReady || !g_validBinExecable) {
        GTEST_SKIP() << g_validBinPath << " not executable in this environment, skip notify check";
    }
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    AppSpawningCtx *property = nullptr;
    int fds[2] = {-1, -1};
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;  // 隔离其它用例遗留的全局 mgr 模式
        mgr->content.notifyResToParent = NotifyResToParent;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");
        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add bin path");

        property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        APPSPAWN_CHECK(pipe(fds) == 0, break, "Failed to create pipe");
        property->forkCtx.fd[0] = fds[0];
        property->forkCtx.fd[1] = fds[1];

        // PRE_RELY 门禁：路径校验通过，本阶段不写结果通道
        ret = CheckServiceBinExecTarget(mgr, property);
        EXPECT_EQ(ret, 0);
        EXPECT_EQ(property->forkCtx.fd[1], fds[1]);

        // exec 前复校验：只校验路径、不写结果通道；成功回写由 AppSpawnServiceBinRunTarget
        // 在 execv 之前调用 ClearEnvAndReturnSuccess 完成（见 ace_adapter.cpp）
        char pathBuf[PATH_MAX + 1] = {0};
        ret = PrepareServiceBinExec(mgr, property, pathBuf, sizeof(pathBuf));
        EXPECT_EQ(ret, 0);
        EXPECT_STREQ(pathBuf, g_validBinPath.c_str());
        EXPECT_EQ(property->forkCtx.fd[1], fds[1]);

        ret = 0;
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_PrepareDaemonExec_InvalidPath_001
 * @tc.desc: daemon 报文缺 daemon_bin_path 时 PRE_RELY 门禁与 exec 前复校验都返回 MSG_INVALID，
 *           且 hook 自身不写结果通道（由框架统一回写，避免误报成功）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_PrepareDaemonExec_InvalidPath_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    AppSpawningCtx *property = nullptr;
    int fds[2] = {-1, -1};
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;
        mgr->content.notifyResToParent = NotifyResToParent;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");

        property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        APPSPAWN_CHECK(pipe(fds) == 0, break, "Failed to create pipe");
        property->forkCtx.fd[0] = fds[0];
        property->forkCtx.fd[1] = fds[1];

        // PRE_RELY 门禁：缺 daemon_bin_path → 返回 MSG_INVALID；本 hook 不写结果通道，
        // 由 AppSpawnChild 的统一失败路径 NotifyResToParent(ret) 回写（否则会"先回写再失败"）。
        ret = CheckServiceBinExecTarget(mgr, property);
        EXPECT_EQ(ret, APPSPAWN_MSG_INVALID);
        EXPECT_EQ(property->forkCtx.fd[1], fds[1]);

        // exec 前复校验（PrepareServiceBinExec）：同样拒绝且不写结果通道
        char pathBuf[PATH_MAX + 1] = {0};
        ret = PrepareServiceBinExec(mgr, property, pathBuf, sizeof(pathBuf));
        EXPECT_EQ(ret, APPSPAWN_MSG_INVALID);
        EXPECT_EQ(pathBuf[0], '\0');
        EXPECT_EQ(property->forkCtx.fd[1], fds[1]);

        ret = 0;
    } while (0);
    if (property != nullptr) {
        property->forkCtx.fd[0] = -1;
        property->forkCtx.fd[1] = -1;
    }
    if (fds[0] >= 0) {
        (void)close(fds[0]);
    }
    if (fds[1] >= 0) {
        (void)close(fds[1]);
    }
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_CheckAppSpawnMsg_NonAppspawnMode_001
 * @tc.desc: AC-1.5 - MSG_SPAWN_SERVICE_BIN 仅在 appspawn 通道受理，其它 spawner 返回 APPSPAWN_MSG_INVALID
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_CheckAppSpawnMsg_NonAppspawnMode_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_NWEB_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_NWEB_SPAWN;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName()),
            break, "Failed to add standard tlvs");
        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add bin path");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        // 即使是合法路径，非 appspawn 通道也必须拒绝
        EXPECT_EQ(CheckAppSpawnMsg(property->message), APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_MsgTypeOnly_KindNoneRejected_001
 * @tc.desc: MSG_SPAWN_SERVICE_BIN 只带 msgType 不带 kind flag：kind=NONE，仍按 service-bin
 *           语义进入 CheckServiceBinSpawnMsg，被 kind 恰一性检查（daemon/agent/native
 *           必须恰好其一）拒绝；策略解析对无 kind 报文兜底 app 档，不命中任何 bin 档
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_MsgTypeOnly_KindNoneRejected_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create daemon msg");
        // 刻意不置 APP_FLAGS_DAEMON_BIN：只满足 msgType 一个闸门
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");
        // 携带 daemon_bin_path 也不影响结论：非 daemon 报文时该 ext 是惰性的（消费方均经
        // IsDaemonBinProperty 门禁），能准备就带上以固化这一点
        if (!g_validBinPath.empty()) {
            ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
                reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
            APPSPAWN_CHECK(ret == 0, break, "Failed to add bin path");
        }

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        // 缺 kind flag：kind=NONE，仍进 CheckServiceBinSpawnMsg，
        // 被 kind 恰一性检查（daemon/agent/native 必须恰好其一）拒绝
        EXPECT_FALSE(IsDaemonBinMsg(property->message));
        EXPECT_EQ(CheckAppSpawnMsg(property->message), APPSPAWN_MSG_INVALID);
        // 被拒报文的策略解析仍兜底 app 档，不命中任何 bin 档
        const SpawnPolicy *pl = ResolvePolicy(property);
        APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
        EXPECT_STREQ(pl->name, "app");
        EXPECT_EQ(pl->execFrom, POLICY_SRC_TLV_HAP_ENTRY);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_Daemon_FlagOnAppMsgType_001
 * @tc.desc: 双闸门 - MSG_APP_SPAWN 携带 APP_FLAGS_DAEMON_BIN 仍按 app 处理（flag 不能单独提权）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_Daemon_FlagOnAppMsgType_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        reqHandle = g_testHelper.CreateMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");
        // 只有 flag、没有 MSG_SPAWN_SERVICE_BIN：属于普通 app 报文
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_DAEMON_BIN);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set daemon bin flag");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        EXPECT_FALSE(IsDaemonBinMsg(property->message));
        const SpawnPolicy *pl = ResolvePolicy(property);
        APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
        EXPECT_STREQ(pl->name, "app");
        EXPECT_EQ(pl->uidFrom, POLICY_SRC_TLV_DAC);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_AgentBin_Classify_001
 * @tc.desc: agentbin - MSG_SPAWN_SERVICE_BIN + APP_FLAGS_AGENT_BIN 构成独立 kind：
 *           分类互斥（非 daemon）、命中 agentbin 策略（身份取 TLV、selinux 走应用流程、
 *           exec 取 ext）；不携带额外 selinux 字段，入口校验通过（返回 0）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_Classify_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;
        mgr->content.notifyResToParent = NotifyResToParent;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create agent bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_AGENT_BIN);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set agent bin flag");
        // agentbin carries no selinux field; the bin path is its only ext.
        // It must be added before GetAppProperty,
        // which snapshots the request and frees reqHandle.
        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_DAEMON_BIN_PATH,
            reinterpret_cast<const uint8_t *>(g_validBinPath.c_str()), strlen(g_validBinPath.c_str()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add agent bin path");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        // kind 分类：agent 成立、daemon 不成立（互斥）
        EXPECT_TRUE(IsAgentBinMsg(property->message));
        EXPECT_FALSE(IsDaemonBinMsg(property->message));
        EXPECT_NE(CheckAppSpawnMsgFlag(property->message, TLV_MSG_FLAGS, APP_FLAGS_AGENT_BIN), 0);
        EXPECT_EQ(CheckAppSpawnMsgFlag(property->message, TLV_MSG_FLAGS, APP_FLAGS_DAEMON_BIN), 0);

        // 策略命中：g_profiles[2]（agentbin）
        const SpawnPolicy *pl = ResolvePolicy(property);
        APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
        EXPECT_STREQ(pl->name, "agentbin");
        EXPECT_EQ(pl->uidFrom, POLICY_SRC_TLV_DAC);
        EXPECT_EQ(pl->gidFrom, POLICY_SRC_TLV_DAC);
        EXPECT_EQ(pl->capsFrom, POLICY_SRC_TLV_CAPS);
        EXPECT_EQ(pl->selinuxFrom, POLICY_SRC_TLV_SELINUX);
        EXPECT_EQ(pl->execFrom, POLICY_SRC_EXT_BIN_PATH);

        // selinux domain follows the regular app flow: no caller-supplied label,
        // so a request with only the standard TLVs and the bin path passes
        // the entry check.
        EXPECT_EQ(CheckAppSpawnMsg(property->message), 0);

        DeleteAppSpawningCtx(property);
        ret = 0;
    } while (0);
    DeleteAppSpawnMgr(mgr);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_ServiceBinKindFlag_Conflict_001
 * @tc.desc: kind 标记互斥 - MSG_SPAWN_SERVICE_BIN 同时携带 APP_FLAGS_DAEMON_BIN 与
 *           APP_FLAGS_AGENT_BIN：入口直接拒绝（APPSPAWN_MSG_INVALID），不进入任何 kind 策略
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_ServiceBinKindFlag_Conflict_001, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create service bin msg");
        // 同一报文同时置 daemon 与 agent 两个 kind 标记：非法
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, true),
            break, "Failed to add standard tlvs");
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_AGENT_BIN);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set agent bin flag");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        EXPECT_TRUE(IsDaemonBinMsg(property->message));
        EXPECT_TRUE(IsAgentBinMsg(property->message));
        // kind 冲突：入口拒绝
        EXPECT_EQ(CheckAppSpawnMsg(property->message), APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_ServiceBinKindFlag_Conflict_002
 * @tc.desc: kind 标记互斥 - MSG_SPAWN_SERVICE_BIN 同时携带 APP_FLAGS_AGENT_BIN 与
 *           APP_FLAGS_NATIVE_BIN（无 daemon flag）：入口直接拒绝（APPSPAWN_MSG_INVALID），
 *           验证三路互斥对新增 kind flag 同样成立
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_ServiceBinKindFlag_Conflict_002, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create service bin msg");
        // 同一报文同时置 agent 与 native 两个 kind 标记：非法
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_AGENT_BIN);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set agent bin flag");
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_NATIVE_BIN);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set native bin flag");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        EXPECT_TRUE(IsAgentBinMsg(property->message));
        EXPECT_TRUE(IsNativeBinMsg(property->message));
        // kind 冲突：入口拒绝
        EXPECT_EQ(CheckAppSpawnMsg(property->message), APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}


/**
 * @tc.name: App_Spawn_AgentBin_OwnerMismatch_001
 * @tc.desc: agentbin 执行文件属主校验（固定口径）：bin 文件由可信方（root/
 *           installs）放置，属主不可能是应用 uid；属主 ∉ {0, installs} 时
 *           exec 前校验拒绝（APPSPAWN_MSG_INVALID）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_OwnerMismatch_001, TestSize.Level0)
{
    if (!g_validBinReady) {
        GTEST_SKIP() << g_validBinPath << " not ready, skip agent bin owner mismatch check";
    }
    std::string agentBinPath = g_libsDir + "/" + AGENT_BIN_NAME;
    if (!PrepareAgentBinFile(agentBinPath, TEST_DAC_ID)) {
        GTEST_SKIP() << agentBinPath << " cannot be prepared with non-whitelisted owner";
    }
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    AppSpawningCtx *property = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;
        mgr->content.notifyResToParent = NotifyResToParent;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");
        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create agent bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddAgentBinMsgInfo(reqHandle, agentBinPath), break, "Failed to add agent bin info");

        property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        const AppDacInfo *dacInfo = reinterpret_cast<const AppDacInfo *>(
            GetAppProperty(property, TLV_DAC_INFO));
        APPSPAWN_CHECK(dacInfo != nullptr, break, "Failed to get dac info");
        EXPECT_EQ(dacInfo->uid, TEST_DAC_ID);

        // 属主为应用 uid（固定白名单 0/3060 之外）：exec 前校验拒绝
        char pathBuf[PATH_MAX + 1] = {0};
        ret = PrepareServiceBinExec(mgr, property, pathBuf, sizeof(pathBuf));
        EXPECT_EQ(ret, APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    (void)unlink(agentBinPath.c_str());
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_AgentBin_OwnerMatch_001
 * @tc.desc: agentbin 执行文件属主 ∈ 信任白名单（root/installs）时 exec 前校验通过，
 *           exec 目标解析为请求 ext:daemon_bin_path（bin 类型固定校验 0/3060）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_OwnerMatch_001, TestSize.Level0)
{
    if (!g_validBinReady) {
        GTEST_SKIP() << g_validBinPath << " not ready, skip agent bin owner match check";
    }
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    AppSpawningCtx *property = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;
        mgr->content.notifyResToParent = NotifyResToParent;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");
        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create agent bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddAgentBinMsgInfo(reqHandle, g_validBinPath), break, "Failed to add agent bin info");

        property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        char pathBuf[PATH_MAX + 1] = {0};
        ret = PrepareServiceBinExec(mgr, property, pathBuf, sizeof(pathBuf));
        EXPECT_EQ(ret, 0);
        EXPECT_STREQ(pathBuf, g_validBinPath.c_str());

        ret = 0;
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_AgentBin_CheckAppSpawnMsg_UserLocked_001
 * @tc.desc: G-2 - 用户未解锁（startup.appspawn.lockstatus_<userId> 为 "1"）时 agentbin 请求
 *           是否放行由策略表 unlockCheck 档位决定：agentbin/nativebin 档已启用 →
 *           CheckAppSpawnMsg 拒绝（解锁完成前请求不进入 fork 流程）。期望值动态取自
 *           ResolvePolicy，改表项启停门禁时本用例无需修改
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_CheckAppSpawnMsg_UserLocked_001, TestSize.Level0)
{
    // dacInfo.appUid = TEST_DAC_ID → userId = 100 → 预检查询 lockstatus_100
    SetParameter("startup.appspawn.lockstatus_100", "1");  // storage_manager：用户未解锁
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create agent bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false,
            TEST_DAC_ID), break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddAgentBinMsgInfo(reqHandle, g_validBinPath), break, "Failed to add agent bin info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");
        APPSPAWN_CHECK(property->message != nullptr, break, "message is null");

        ret = CheckAppSpawnMsg(property->message);
        const SpawnPolicy *pl = ResolvePolicy(property);
        EXPECT_NE(pl, nullptr);
        EXPECT_EQ(ret, (pl != nullptr && pl->unlockCheck) ? APPSPAWN_MSG_INVALID : 0)
            << "unlock gate behavior must follow policy table unlockCheck tier";

        ret = 0;
    } while (0);
    SetParameter("startup.appspawn.lockstatus_100", "");  // 清理，避免影响其他用例
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_AgentBin_CheckAppSpawnMsg_UserUnlocked_001
 * @tc.desc: G-2 - agentbin 请求在用户解锁完成（startup.appspawn.lockstatus_<userId> 为 "0"）
 *           → CheckAppSpawnMsg 恒通过（返回 0，无论 unlockCheck 档位开/关）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_CheckAppSpawnMsg_UserUnlocked_001, TestSize.Level0)
{
    SetParameter("startup.appspawn.lockstatus_100", "0");  // storage_manager：解锁完成
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create agent bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false,
            TEST_DAC_ID), break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddAgentBinMsgInfo(reqHandle, g_validBinPath), break, "Failed to add agent bin info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");
        APPSPAWN_CHECK(property->message != nullptr, break, "message is null");

        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, 0);

        ret = 0;
    } while (0);
    SetParameter("startup.appspawn.lockstatus_100", "");  // 清理，避免影响其他用例
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_AgentBin_CheckAppSpawnMsg_AccountZero_001
 * @tc.desc: G-2 - account 0（dacInfo.appUid 为 0）无凭据加密存储，视为已解锁：
 *           即使 lockstatus 参数指示锁定也不查询参数、CheckAppSpawnMsg 通过
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_CheckAppSpawnMsg_AccountZero_001, TestSize.Level0)
{
    SetParameter("startup.appspawn.lockstatus_0", "1");  // 即使存在锁定指示也应被特例放行
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create agent bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");  // appUid 缺省 0 → account 0 特例
        APPSPAWN_CHECK(AddAgentBinMsgInfo(reqHandle, g_validBinPath), break, "Failed to add agent bin info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");
        APPSPAWN_CHECK(property->message != nullptr, break, "message is null");

        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, 0);

        ret = 0;
    } while (0);
    SetParameter("startup.appspawn.lockstatus_0", "");  // 清理，避免影响其他用例
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_ServiceBin_UnlockPolicy_001
 * @tc.desc: G-2 用户解锁门禁是策略表独立档位：
 *           agentbin/nativebin 已启用（true），app/daemon-owned 恒 false；
 *           启停门禁仅改表项（分派零改动）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_ServiceBin_UnlockPolicy_001, TestSize.Level0)
{
    // 仅断言策略表档位，bin path 只作为 ext 字符串写入报文，不依赖 exec 文件存在（无需 root）
    // kind 由 msg flags 决定（daemon/agent/native 互斥三选一，全无为 app 兜底档）
    struct KindCase {
        const char *kindName;
        int kindFlag;               // -1: 不设 kind flag（app 兜底档）
        bool expectUnlockCheck;
    } kindCases[] = {
        {"app", -1, false},
        {"daemon-owned", APP_FLAGS_DAEMON_BIN, false},
        {"agentbin", APP_FLAGS_AGENT_BIN, true},
        {"nativebin", APP_FLAGS_NATIVE_BIN, true},
    };
    AppSpawnMgr *mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
    EXPECT_NE(mgr, nullptr);
    if (mgr == nullptr) {
        return;
    }
    mgr->content.mode = MODE_FOR_APP_SPAWN;
    mgr->content.notifyResToParent = NotifyResToParent;
    bool allOk = true;
    for (auto &kindCase : kindCases) {
        AppSpawnClientHandle clientHandle = nullptr;
        AppSpawningCtx *property = nullptr;
        if (!BuildServiceBinLabelProperty(kindCase.kindFlag, false, clientHandle, property)) {
            allOk = false;
        } else {
            const SpawnPolicy *pl = ResolvePolicy(property);
            EXPECT_NE(pl, nullptr);
            if (pl != nullptr) {
                EXPECT_EQ(pl->unlockCheck, kindCase.expectUnlockCheck)
                    << "kind " << kindCase.kindName << " unlockCheck mismatch";
            }
        }
        DeleteAppSpawningCtx(property);
        AppSpawnClientDestroy(clientHandle);
    }
    DeleteAppSpawnMgr(mgr);
    EXPECT_TRUE(allOk);
}

/**
 * @tc.name: App_Spawn_AgentBin_FlagOnAppMsgType_001
 * @tc.desc: 双闸门 - MSG_APP_SPAWN 携带 APP_FLAGS_AGENT_BIN / APP_FLAGS_NATIVE_BIN 仍按 app 处理：
 *           kind flag 只在 MSG_SPAWN_SERVICE_BIN 报文上生效（msgType 守卫），
 *           IsServiceBinKindMsg / IsAgentBinMsg / IsNativeBinMsg 均为 false、kind=NONE、
 *           命中 app 策略、CheckEnableUnlock 为 false，入口按普通应用校验放行
 *           （daemon flag 的同款用例见 App_Spawn_Daemon_FlagOnAppMsgType_001）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_FlagOnAppMsgType_001, TestSize.Level0)
{
    struct KindFlagCase {
        const char *flagName;
        int kindFlag;
    } flagCases[] = {
        {"APP_FLAGS_AGENT_BIN", APP_FLAGS_AGENT_BIN},
        {"APP_FLAGS_NATIVE_BIN", APP_FLAGS_NATIVE_BIN},
    };
    bool allOk = true;
    for (auto &flagCase : flagCases) {
        AppSpawnClientHandle clientHandle = nullptr;
        AppSpawningCtx *property = nullptr;
        bool ok = false;
        do {
            int ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
            APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

            AppSpawnReqMsgHandle reqHandle = 0;
            ret = AppSpawnReqMsgCreate(MSG_APP_SPAWN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
            APPSPAWN_CHECK(ret == 0, break, "Failed to create app msg");
            // 补齐标准 TLV（bundle/token/domain/dac）以满足入口的必选 TLV 检查；此处不设任何 kind flag
            APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
                break, "Failed to add standard tlvs");
            // 只有 kind flag、没有 MSG_SPAWN_SERVICE_BIN：属于普通 app 报文
            ret = AppSpawnReqMsgSetAppFlag(reqHandle, static_cast<AppFlagsIndex>(flagCase.kindFlag));
            APPSPAWN_CHECK(ret == 0, break, "Failed to set kind flag on app msg");

            property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
            APPSPAWN_CHECK(property != nullptr && property->message != nullptr, break, "Failed to get property");
            ok = true;

            // flag 已写入报文，但 msgType 守卫使所有 kind 判定一律为 false
            EXPECT_NE(CheckAppSpawnMsgFlag(property->message, TLV_MSG_FLAGS, flagCase.kindFlag), 0)
                << flagCase.flagName;
            EXPECT_FALSE(IsServiceBinKindMsg(property->message)) << flagCase.flagName;
            EXPECT_FALSE(IsAgentBinMsg(property->message)) << flagCase.flagName;
            EXPECT_FALSE(IsNativeBinMsg(property->message)) << flagCase.flagName;
            EXPECT_FALSE(IsDaemonBinMsg(property->message)) << flagCase.flagName;
            EXPECT_EQ(GetServiceBinKind(property->message), SERVICE_BIN_KIND_NONE) << flagCase.flagName;

            const SpawnPolicy *pl = ResolvePolicy(property);
            APPSPAWN_CHECK(pl != nullptr, break, "ResolvePolicy returned NULL");
            EXPECT_STREQ(pl->name, "app") << flagCase.flagName;
            EXPECT_EQ(pl->kind, SERVICE_BIN_KIND_NONE) << flagCase.flagName;
            EXPECT_EQ(pl->execFrom, POLICY_SRC_TLV_HAP_ENTRY) << flagCase.flagName;
            EXPECT_FALSE(CheckEnableUnlock(property->message)) << flagCase.flagName;

            // 入口不分流到 CheckServiceBinSpawnMsg，按普通应用语义放行
            EXPECT_EQ(CheckAppSpawnMsg(property->message), 0) << flagCase.flagName;
        } while (0);
        allOk = allOk && ok;
        DeleteAppSpawningCtx(property);
        AppSpawnClientDestroy(clientHandle);
    }
    EXPECT_TRUE(allOk);
}

/**
 * @tc.name: App_Spawn_ServiceBinKindFlag_Conflict_003
 * @tc.desc: kind 标记互斥 - MSG_SPAWN_SERVICE_BIN 同时携带 APP_FLAGS_DAEMON_BIN 与
 *           APP_FLAGS_NATIVE_BIN（无 agent flag）：入口直接拒绝（APPSPAWN_MSG_INVALID）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_ServiceBinKindFlag_Conflict_003, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create service bin msg");
        // 同一报文同时置 daemon 与 native 两个 kind 标记：非法
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, true),
            break, "Failed to add standard tlvs");
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_NATIVE_BIN);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set native bin flag");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        EXPECT_TRUE(IsDaemonBinMsg(property->message));
        EXPECT_TRUE(IsNativeBinMsg(property->message));
        EXPECT_FALSE(IsAgentBinMsg(property->message));
        // kind 冲突：入口拒绝
        EXPECT_EQ(CheckAppSpawnMsg(property->message), APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_ServiceBinKindFlag_Conflict_004
 * @tc.desc: kind 标记互斥 - MSG_SPAWN_SERVICE_BIN 同时携带 daemon / agent / native 三个 kind flag：
 *           入口直接拒绝（APPSPAWN_MSG_INVALID）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_ServiceBinKindFlag_Conflict_004, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create service bin msg");
        // 同一报文同时置三个 kind 标记：非法
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, true),
            break, "Failed to add standard tlvs");
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_AGENT_BIN);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set agent bin flag");
        ret = AppSpawnReqMsgSetAppFlag(reqHandle, APP_FLAGS_NATIVE_BIN);
        APPSPAWN_CHECK(ret == 0, break, "Failed to set native bin flag");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        EXPECT_TRUE(IsDaemonBinMsg(property->message));
        EXPECT_TRUE(IsAgentBinMsg(property->message));
        EXPECT_TRUE(IsNativeBinMsg(property->message));
        // kind 冲突：入口拒绝
        EXPECT_EQ(CheckAppSpawnMsg(property->message), APPSPAWN_MSG_INVALID);

        ret = 0;
    } while (0);
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_AgentBin_OwnerInstalls_001
 * @tc.desc: agentbin 执行文件属主为 installs（3060）时 exec 前属主校验通过（可信属主白名单
 *           {root, installs} 的非 root 分支），exec 目标解析为请求 ext:daemon_bin_path
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_AgentBin_OwnerInstalls_001, TestSize.Level0)
{
    if (!g_validBinReady) {
        GTEST_SKIP() << g_validBinPath << " not ready, skip agent bin installs owner check";
    }
    std::string agentBinPath = g_libsDir + "/" + AGENT_BIN_INSTALLS_NAME;
    if (!PrepareAgentBinFile(agentBinPath, TEST_INSTALLS_UID)) {
        GTEST_SKIP() << agentBinPath << " cannot be prepared with installs owner";
    }
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawnMgr *mgr = nullptr;
    AppSpawningCtx *property = nullptr;
    int ret = -1;
    do {
        mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        APPSPAWN_CHECK(mgr != nullptr, break, "Failed to create mgr");
        mgr->content.mode = MODE_FOR_APP_SPAWN;
        mgr->content.notifyResToParent = NotifyResToParent;

        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");
        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create agent bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false),
            break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddAgentBinMsgInfo(reqHandle, agentBinPath), break, "Failed to add agent bin info");

        property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");

        // 属主 installs ∈ 白名单：exec 前校验通过
        char pathBuf[PATH_MAX + 1] = {0};
        ret = PrepareServiceBinExec(mgr, property, pathBuf, sizeof(pathBuf));
        EXPECT_EQ(ret, 0);
        EXPECT_STREQ(pathBuf, agentBinPath.c_str());

        ret = 0;
    } while (0);
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    DeleteAppSpawnMgr(mgr);
    (void)unlink(agentBinPath.c_str());
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_NativeBin_CheckAppSpawnMsg_UserLocked_001
 * @tc.desc: nativebin 入口链路端到端 - 用户未解锁（startup.appspawn.lockstatus_<userId> 为 "1"）时，
 *           nativebin 请求通过 kind 恰一性检查后由 unlockCheck 档位拒绝（APPSPAWN_MSG_INVALID）。
 *           期望值动态取自 ResolvePolicy，与 agentbin 用例同口径
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_NativeBin_CheckAppSpawnMsg_UserLocked_001, TestSize.Level0)
{
    // dacInfo.appUid = TEST_DAC_ID → userId = 100 → 预检查询 lockstatus_100
    SetParameter("startup.appspawn.lockstatus_100", "1");  // storage_manager：用户未解锁
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create native bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false,
            TEST_DAC_ID), break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddNativeBinMsgInfo(reqHandle, g_validBinPath), break, "Failed to add native bin info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");
        APPSPAWN_CHECK(property->message != nullptr, break, "message is null");
        EXPECT_EQ(GetServiceBinKind(property->message), SERVICE_BIN_KIND_NATIVE);

        ret = CheckAppSpawnMsg(property->message);
        const SpawnPolicy *pl = ResolvePolicy(property);
        EXPECT_NE(pl, nullptr);
        EXPECT_EQ(ret, (pl != nullptr && pl->unlockCheck) ? APPSPAWN_MSG_INVALID : 0)
            << "unlock gate behavior must follow policy table unlockCheck tier";

        ret = 0;
    } while (0);
    SetParameter("startup.appspawn.lockstatus_100", "");  // 清理，避免影响其他用例
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_NativeBin_CheckAppSpawnMsg_UserUnlocked_001
 * @tc.desc: nativebin 入口链路端到端 - 用户解锁完成（startup.appspawn.lockstatus_<userId> 为 "0"）时，
 *           nativebin 请求通过全部入口校验（kind 恰一、解锁门禁、dac、路径白名单），CheckAppSpawnMsg 返回 0
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_NativeBin_CheckAppSpawnMsg_UserUnlocked_001, TestSize.Level0)
{
    SetParameter("startup.appspawn.lockstatus_100", "0");  // storage_manager：解锁完成
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to init client");

        ret = AppSpawnReqMsgCreate(MSG_SPAWN_SERVICE_BIN, g_testHelper.GetDefaultTestAppBundleName(), &reqHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create native bin msg");
        APPSPAWN_CHECK(AddDaemonStandardTlvs(reqHandle, g_testHelper.GetDefaultTestAppBundleName(), 1, false,
            TEST_DAC_ID), break, "Failed to add standard tlvs");
        APPSPAWN_CHECK(AddNativeBinMsgInfo(reqHandle, g_validBinPath), break, "Failed to add native bin info");

        AppSpawningCtx *property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK(property != nullptr, break, "Failed to get property");
        APPSPAWN_CHECK(property->message != nullptr, break, "message is null");
        EXPECT_EQ(GetServiceBinKind(property->message), SERVICE_BIN_KIND_NATIVE);

        ret = CheckAppSpawnMsg(property->message);
        EXPECT_EQ(ret, 0);

        ret = 0;
    } while (0);
    SetParameter("startup.appspawn.lockstatus_100", "");  // 清理，避免影响其他用例
    AppSpawnClientDestroy(clientHandle);
    ASSERT_EQ(ret, 0);
}

/**
 * @tc.name: App_Spawn_ServiceBin_Predicates_NullMsg_001
 * @tc.desc: service-bin 判定接口对 NULL message 的防御分支：IsServiceBinKindMsg / IsAgentBinMsg /
 *           IsNativeBinMsg / IsDaemonBinMsg 均返回 false，GetServiceBinKind 返回 NONE，
 *           CheckEnableUnlock(NULL) 经 app 兜底档返回 false（不解引用、不崩溃）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_ServiceBin_Predicates_NullMsg_001, TestSize.Level0)
{
    EXPECT_FALSE(IsServiceBinKindMsg(nullptr));
    EXPECT_FALSE(IsAgentBinMsg(nullptr));
    EXPECT_FALSE(IsNativeBinMsg(nullptr));
    EXPECT_FALSE(IsDaemonBinMsg(nullptr));
    EXPECT_EQ(GetServiceBinKind(nullptr), SERVICE_BIN_KIND_NONE);
    EXPECT_FALSE(CheckEnableUnlock(nullptr));
}

/**
 * @tc.name: App_Spawn_ServiceBin_CheckEnableUnlock_001
 * @tc.desc: CheckEnableUnlock 返回值直接断言（此前仅经 CheckAppSpawnMsg 的短路求值间接覆盖）：
 *           agentbin / nativebin → true；daemon-owned / 无 kind flag 的 service-bin（app 兜底档）→ false。
 *           仅依赖策略表与报文 flag，不依赖 exec 文件存在（无需 root）
 * @tc.type: FUNC
 * @tc.level: Level0
 */
HWTEST_F(AppSpawnDaemonSpawnTest, App_Spawn_ServiceBin_CheckEnableUnlock_001, TestSize.Level0)
{
    struct KindCase {
        const char *kindName;
        int kindFlag;       // -1: 不设 kind flag（app 兜底档）
        bool expectUnlock;
    } kindCases[] = {
        {"none", -1, false},
        {"daemon-owned", APP_FLAGS_DAEMON_BIN, false},
        {"agentbin", APP_FLAGS_AGENT_BIN, true},
        {"nativebin", APP_FLAGS_NATIVE_BIN, true},
    };
    AppSpawnMgr *mgr = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
    EXPECT_NE(mgr, nullptr);
    if (mgr == nullptr) {
        return;
    }
    mgr->content.mode = MODE_FOR_APP_SPAWN;
    mgr->content.notifyResToParent = NotifyResToParent;
    bool allOk = true;
    for (auto &kindCase : kindCases) {
        AppSpawnClientHandle clientHandle = nullptr;
        AppSpawningCtx *property = nullptr;
        if (!BuildServiceBinLabelProperty(kindCase.kindFlag, false, clientHandle, property)) {
            allOk = false;
        } else {
            EXPECT_EQ(CheckEnableUnlock(property->message), kindCase.expectUnlock)
                << "kind " << kindCase.kindName << " CheckEnableUnlock mismatch";
            // 与策略表档位一致
            const SpawnPolicy *pl = ResolvePolicy(property);
            EXPECT_NE(pl, nullptr);
            if (pl != nullptr) {
                EXPECT_EQ(pl->unlockCheck, kindCase.expectUnlock)
                    << "kind " << kindCase.kindName << " unlockCheck mismatch";
            }
        }
        DeleteAppSpawningCtx(property);
        AppSpawnClientDestroy(clientHandle);
    }
    DeleteAppSpawnMgr(mgr);
    EXPECT_TRUE(allOk);
}
