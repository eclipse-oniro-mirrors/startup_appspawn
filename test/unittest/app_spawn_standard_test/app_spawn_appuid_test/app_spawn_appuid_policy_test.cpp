/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <cerrno>
#include <memory>

#include <gtest/gtest.h>

#include "app_spawn_appuid_test_helper.h"
#include "appspawn_adapter.h"
#include "seccomp_policy.h"
#include "spawn_policy.h"

using namespace testing::ext;
using OHOS::AppUidTest::BuildAppUidDaemonProperty;
using OHOS::AppUidTest::BuildAppUidProperty;
using OHOS::AppUidTest::CleanupAppUidProperty;

extern "C" {
int SetAppUidGid(const AppSpawnMgr *content, const AppSpawningCtx *property);
}

namespace {

constexpr uint32_t TEST_UID = 20010029;
constexpr uint32_t TEST_APP_UID = 20010029;

using AppUidMgrPtr = std::unique_ptr<AppSpawnMgr, decltype(&DeleteAppSpawnMgr)>;
using AppUidPropertyPtr = std::unique_ptr<AppSpawningCtx, decltype(&CleanupAppUidProperty)>;

class AppUidPolicyTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}

    void SetUp() override
    {
        savedNoShareFs_ = IsNoShareFsEnable();
        SetNoShareFsEnable(false);
        AppUidMockReset();
        AppUidMockClearCurrentIdentity();
    }

    void TearDown() override
    {
        SetNoShareFsEnable(savedNoShareFs_);
        AppUidMockReset();
        AppUidMockClearCurrentIdentity();
    }

private:
    bool savedNoShareFs_ = false;
};

AppUidMgrPtr CreateTestMgr()
{
    return AppUidMgrPtr(CreateAppSpawnMgr(MODE_FOR_APP_SPAWN), DeleteAppSpawnMgr);
}

}  // namespace

/*
 * @tc.name: AppUid_DaemonFixedPolicy_SetUidGid_001
 * @tc.desc: daemon-owned policy keeps fixed uid/gid, skips setresgid/setresuid and still installs APP_CUSTOM seccomp.
 */
HWTEST_F(AppUidPolicyTest, AppUid_DaemonFixedPolicy_SetUidGid_001, TestSize.Level0)
{
    AppUidMgrPtr mgr = CreateTestMgr();
    ASSERT_NE(mgr, nullptr);
    AppUidPropertyPtr property(BuildAppUidDaemonProperty("com.test.daemon", TEST_UID, TEST_APP_UID),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);

    AppUidMockSetCurrentUid(0);
    AppUidMockSetCurrentGid(0);
    EXPECT_EQ(SetAppUidGid(mgr.get(), property.get()), 0);

    EXPECT_EQ(AppUidMockSetresgidCallCount(), 0);
    EXPECT_EQ(AppUidMockSetresuidCallCount(), 0);
    EXPECT_EQ(AppUidMockGetSeccompPolicyCallCount(), 1);
    EXPECT_STREQ(AppUidMockGetLastSeccompPolicyName(), APP_CUSTOM);
}

/*
 * @tc.name: AppUid_DaemonFixedPolicy_IdentityMismatch_001
 * @tc.desc: daemon-owned policy rejects a process identity that differs from its fixed uid/gid.
 */
HWTEST_F(AppUidPolicyTest, AppUid_DaemonFixedPolicy_IdentityMismatch_001, TestSize.Level0)
{
    AppUidMgrPtr mgr = CreateTestMgr();
    ASSERT_NE(mgr, nullptr);
    AppUidPropertyPtr property(BuildAppUidDaemonProperty("com.test.daemon", TEST_UID, TEST_APP_UID),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);

    AppUidMockSetCurrentUid(0);
    AppUidMockSetCurrentGid(1);
    EXPECT_EQ(SetAppUidGid(mgr.get(), property.get()), APPSPAWN_ARG_INVALID);

    EXPECT_EQ(AppUidMockSetresgidCallCount(), 0);
    EXPECT_EQ(AppUidMockSetresuidCallCount(), 0);
    EXPECT_EQ(AppUidMockGetSeccompPolicyCallCount(), 0);
}

/*
 * @tc.name: AppUid_DaemonFixedPolicy_ResolvePolicy_001
 * @tc.desc: daemon-owned policy enables seccomp after d19e5c86.
 */
HWTEST_F(AppUidPolicyTest, AppUid_DaemonFixedPolicy_ResolvePolicy_001, TestSize.Level0)
{
    AppUidPropertyPtr property(BuildAppUidDaemonProperty("com.test.daemon", TEST_UID, TEST_APP_UID),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);

    const SpawnPolicy *pl = ResolvePolicy(property.get());
    ASSERT_NE(pl, nullptr);
    EXPECT_STREQ(pl->name, "daemon-owned");
    EXPECT_EQ(pl->uidFrom, POLICY_SRC_FIXED);
    EXPECT_TRUE(pl->secCompEnable);
}

/*
 * @tc.name: AppUid_TlvPolicy_SetUidGid_001
 * @tc.desc: app policy changes gid/uid from DAC and installs the default APP seccomp policy.
 */
HWTEST_F(AppUidPolicyTest, AppUid_TlvPolicy_SetUidGid_001, TestSize.Level0)
{
    AppUidMgrPtr mgr = CreateTestMgr();
    ASSERT_NE(mgr, nullptr);
    AppUidPropertyPtr property(BuildAppUidProperty("com.test.normalapp", TEST_UID, TEST_APP_UID, false),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);

    EXPECT_EQ(SetAppUidGid(mgr.get(), property.get()), 0);
    EXPECT_EQ(AppUidMockSetresgidCallCount(), 1);
    EXPECT_EQ(AppUidMockSetresuidCallCount(), 1);
    EXPECT_EQ(AppUidMockGetSeccompPolicyCallCount(), 1);
#ifdef NORMAL_SANDBOX
    EXPECT_STREQ(AppUidMockGetLastSeccompPolicyName(), APP_NORMAL);
#else
    EXPECT_STREQ(AppUidMockGetLastSeccompPolicyName(), APP_NAME);
#endif
}

/*
 * @tc.name: AppUid_CustomSandboxFlag_SeccompPolicy_001
 * @tc.desc: APP_FLAGS_CUSTOM_SANDBOX still selects APP_CUSTOM; daemon flag covers the d19 OR operand.
 */
HWTEST_F(AppUidPolicyTest, AppUid_CustomSandboxFlag_SeccompPolicy_001, TestSize.Level0)
{
    AppUidMgrPtr mgr = CreateTestMgr();
    ASSERT_NE(mgr, nullptr);
    AppUidPropertyPtr property(BuildAppUidProperty("com.test.custom", TEST_UID, TEST_APP_UID, true),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);

    EXPECT_EQ(SetSeccompFilter(mgr.get(), property.get()), 0);
    EXPECT_EQ(AppUidMockGetSeccompPolicyCallCount(), 1);
    EXPECT_STREQ(AppUidMockGetLastSeccompPolicyName(), APP_CUSTOM);
}

/*
 * @tc.name: AppUid_TlvPolicy_SetResgidFailure_001
 * @tc.desc: setresgid failure aborts before seccomp and setresuid.
 */
HWTEST_F(AppUidPolicyTest, AppUid_TlvPolicy_SetResgidFailure_001, TestSize.Level0)
{
    AppUidMgrPtr mgr = CreateTestMgr();
    ASSERT_NE(mgr, nullptr);
    AppUidPropertyPtr property(BuildAppUidProperty("com.test.setgidfail", TEST_UID, TEST_APP_UID, false),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);

    AppUidMockSetSetresgidRet(EPERM);
    EXPECT_EQ(SetAppUidGid(mgr.get(), property.get()), EPERM);
    EXPECT_EQ(AppUidMockSetresgidCallCount(), 1);
    EXPECT_EQ(AppUidMockGetSeccompPolicyCallCount(), 0);
    EXPECT_EQ(AppUidMockSetresuidCallCount(), 0);
}

/*
 * @tc.name: AppUid_TlvPolicy_SeccompFailure_001
 * @tc.desc: SetSeccompFilter failure aborts before setresuid.
 */
HWTEST_F(AppUidPolicyTest, AppUid_TlvPolicy_SeccompFailure_001, TestSize.Level0)
{
    AppUidMgrPtr mgr = CreateTestMgr();
    ASSERT_NE(mgr, nullptr);
    AppUidPropertyPtr property(BuildAppUidProperty("com.test.seccompfail", TEST_UID, TEST_APP_UID, false),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);

    AppUidMockSetSeccompResult(false);
    EXPECT_EQ(SetAppUidGid(mgr.get(), property.get()), -EINVAL);
    EXPECT_EQ(AppUidMockSetresgidCallCount(), 1);
    EXPECT_EQ(AppUidMockGetSeccompPolicyCallCount(), 1);
    EXPECT_EQ(AppUidMockSetresuidCallCount(), 0);
}

/*
 * @tc.name: AppUid_TlvPolicy_SetResuidFailure_001
 * @tc.desc: setresuid failure is reported after seccomp succeeded.
 */
HWTEST_F(AppUidPolicyTest, AppUid_TlvPolicy_SetResuidFailure_001, TestSize.Level0)
{
    AppUidMgrPtr mgr = CreateTestMgr();
    ASSERT_NE(mgr, nullptr);
    AppUidPropertyPtr property(BuildAppUidProperty("com.test.setuidfail", TEST_UID, TEST_APP_UID, false),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);

    AppUidMockSetSetresuidRet(EPERM);
    EXPECT_EQ(SetAppUidGid(mgr.get(), property.get()), EPERM);
    EXPECT_EQ(AppUidMockSetresgidCallCount(), 1);
    EXPECT_EQ(AppUidMockGetSeccompPolicyCallCount(), 1);
    EXPECT_EQ(AppUidMockSetresuidCallCount(), 1);
}

/*
 * @tc.name: AppUid_SubspawnCreate_EarlyReturn_001
 * @tc.desc: creatingInstance still returns before SetAppUid after seccomp and setresuid.
 */
HWTEST_F(AppUidPolicyTest, AppUid_SubspawnCreate_EarlyReturn_001, TestSize.Level0)
{
    AppUidMgrPtr mgr = CreateTestMgr();
    ASSERT_NE(mgr, nullptr);
    AppUidPropertyPtr property(BuildAppUidProperty("com.test.subspawn", TEST_UID, TEST_APP_UID, false),
        CleanupAppUidProperty);
    ASSERT_NE(property, nullptr);
    property->message->msgHeader.msgType = MSG_SUBSPAWN_CREATE;

    EXPECT_EQ(SetAppUidGid(mgr.get(), property.get()), 0);
    EXPECT_EQ(AppUidMockSetresgidCallCount(), 1);
    EXPECT_EQ(AppUidMockGetSeccompPolicyCallCount(), 1);
    EXPECT_STREQ(AppUidMockGetLastSeccompPolicyName(), SUBSPAWN_NAME);
    EXPECT_EQ(AppUidMockSetresuidCallCount(), 1);
    EXPECT_EQ(AppUidMockIoctlCallCount(), 0);
}
