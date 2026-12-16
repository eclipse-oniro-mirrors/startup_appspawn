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

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <unistd.h>
#include <gtest/gtest.h>
#include <cJSON.h>

#include "appspawn_manager.h"
#include "appspawn.h"
#include "appspawn_encaps.h"
#include "app_spawn_utils.h"
#include "app_spawn_stub.h"
#include "app_spawn_test_helper.h"

using namespace testing;
using namespace testing::ext;
using namespace OHOS;
 
namespace OHOS {
static AppSpawnTestHelper g_testHelper;
class AppSpawnCommonTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}
    void SetUp()
    {
        const TestInfo *info = UnitTest::GetInstance()->current_test_info();
        GTEST_LOG_(INFO) << info->test_suite_name() << "." << info->name() << " start";
        APPSPAWN_LOGI("%{public}s.%{public}s start", info->test_suite_name(), info->name());
    }
    void TearDown()
    {
        const TestInfo *info = UnitTest::GetInstance()->current_test_info();
        GTEST_LOG_(INFO) << info->test_suite_name() << "." << info->name() << " end";
        APPSPAWN_LOGI("%{public}s.%{public}s end", info->test_suite_name(), info->name());
    }
};

#ifdef __cplusplus
extern "C" {
#endif
int AddPermissionStrToValue(const char *valueStr, UserEncap *encap);
#ifdef __cplusplus
}
#endif
 
constexpr uint32_t ENCAPS_VALUE_LIMIT_BYTES = 512;
constexpr uint32_t ENCAPS_COUNT_LIMIT = 64;
constexpr uint32_t ENCAPS_INT_ITEMS_LIMIT = ENCAPS_VALUE_LIMIT_BYTES / sizeof(int);

static std::string BuildEncapsNumberArray(uint32_t count)
{
    std::string text = "[";
    for (uint32_t i = 0; i < count; ++i) {
        text += (i == 0) ? "1" : ",1";
    }
    return text + "]";
}
 
static std::string BuildEncapsBoolArray(uint32_t count)
{
    std::string text = "[";
    for (uint32_t i = 0; i < count; ++i) {
        text += (i == 0) ? "true" : ",true";
    }
    return text + "]";
}
 
static std::string BuildEncapsPermissionArray(uint32_t count)
{
    std::string text = "[";
    for (uint32_t i = 0; i < count; ++i) {
        text += (i == 0) ? "{\"a\":1}" : ",{\"a\":1}";
    }
    return text + "]";
}
 
/**
 * @brief WriteEncapsInfo 入参 encapsInfo 为 NULL 时返回 APPSPAWN_ARG_INVALID
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_038, TestSize.Level0)
{
    EXPECT_EQ(WriteEncapsInfo(0, ENCAPS_PERMISSION_TYPE_MODE, nullptr, 0), APPSPAWN_ARG_INVALID);
}
 
/**
 * @brief WriteEncapsInfo 的 encapsType 非合法类型时走 default 分支返回 APPSPAWN_ARG_INVALID
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_039, TestSize.Level0)
{
    UserEncaps encapsInfo = {};
    EXPECT_EQ(WriteEncapsInfo(0, ENCAPS_MAX_TYPE_MODE, &encapsInfo, 0), APPSPAWN_ARG_INVALID);
}
 
/**
 * @brief WriteEncapsInfo 的 ioctl 调用失败时把错误码返回给调用方（ioctl 已桩为 IoctlStub，需注入失败）
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_040, TestSize.Level0)
{
    UserEncaps encapsInfo = {};
    SetIoctlResult(-1);
    EXPECT_EQ(WriteEncapsInfo(0, ENCAPS_PROC_TYPE_MODE, &encapsInfo, 0), -1);
    SetIoctlResult(0);
}
 
/**
 * @brief GetEncapsPermissions 入参文档为 NULL 时返回 NULL 且不改动出参 count
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_041, TestSize.Level0)
{
    int count = -1;
    EXPECT_EQ(GetEncapsPermissions(nullptr, &count), nullptr);
    EXPECT_EQ(count, -1);
}
 
/**
 * @brief 缺少 ohos.encaps.count 字段时 GetEncapsPermissions 返回 NULL
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_042, TestSize.Level0)
{
    cJSON *json = cJSON_Parse("{\"permissions\":[{\"a\":1}]}");
    ASSERT_NE(json, nullptr);
    int count = -1;
    EXPECT_EQ(GetEncapsPermissions(json, &count), nullptr);
    EXPECT_EQ(count, -1);
    cJSON_Delete(json);
}
 
/**
 * @brief 缺少 permissions 字段时 GetEncapsPermissions 返回 NULL
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_043, TestSize.Level0)
{
    cJSON *json = cJSON_Parse("{\"ohos.encaps.count\":1}");
    ASSERT_NE(json, nullptr);
    int count = -1;
    EXPECT_EQ(GetEncapsPermissions(json, &count), nullptr);
    EXPECT_EQ(count, -1);
    cJSON_Delete(json);
}
 
/**
 * @brief encaps 条目数恰好达到上限 64 时 GetEncapsPermissions 正常返回
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_044, TestSize.Level0)
{
    const std::string items = BuildEncapsPermissionArray(ENCAPS_COUNT_LIMIT);
    const std::string doc = "{\"ohos.encaps.count\":" + std::to_string(ENCAPS_COUNT_LIMIT) +
        ",\"permissions\":" + items + "}";
    cJSON *json = cJSON_Parse(doc.c_str());
    ASSERT_NE(json, nullptr);
    int count = 0;
    cJSON *permissions = GetEncapsPermissions(json, &count);
    ASSERT_NE(permissions, nullptr);
    EXPECT_EQ(count, static_cast<int>(ENCAPS_COUNT_LIMIT));
    cJSON_Delete(json);
}
 
/**
 * @brief encaps 条目数超过上限 64 时 GetEncapsPermissions 返回 NULL 并把 count 置为 0
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_045, TestSize.Level0)
{
    const std::string items = BuildEncapsPermissionArray(ENCAPS_COUNT_LIMIT + 1);
    const std::string doc = "{\"ohos.encaps.count\":" + std::to_string(ENCAPS_COUNT_LIMIT + 1) +
        ",\"permissions\":" + items + "}";
    cJSON *json = cJSON_Parse(doc.c_str());
    ASSERT_NE(json, nullptr);
    int count = -1;
    EXPECT_EQ(GetEncapsPermissions(json, &count), nullptr);
    EXPECT_EQ(count, 0);
    cJSON_Delete(json);
}
 
/**
 * @brief 权限成员下标越界时 AddMembersToEncapsInfo 返回 APPSPAWN_ERROR_UTILS_DECODE_JSON_FAIL
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_046, TestSize.Level0)
{
    cJSON *permissions = cJSON_Parse("[{\"first\":1}]");
    ASSERT_NE(permissions, nullptr);
    UserEncaps encapsInfo = {};
    encapsInfo.encap = static_cast<UserEncap *>(calloc(2, sizeof(UserEncap)));
    ASSERT_NE(encapsInfo.encap, nullptr);
    EXPECT_EQ(AddMembersToEncapsInfo(permissions, &encapsInfo, 2), APPSPAWN_ERROR_UTILS_DECODE_JSON_FAIL);
    EXPECT_EQ(encapsInfo.encapsCount, 1u);
    FreeEncapsInfo(&encapsInfo);
    cJSON_Delete(permissions);
}
 
/**
 * @brief 权限对象不含任何成员时 AddMembersToEncapsInfo 返回 APPSPAWN_ERROR_UTILS_DECODE_JSON_FAIL
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_047, TestSize.Level0)
{
    cJSON *permissions = cJSON_Parse("[{}]");
    ASSERT_NE(permissions, nullptr);
    UserEncaps encapsInfo = {};
    encapsInfo.encap = static_cast<UserEncap *>(calloc(1, sizeof(UserEncap)));
    ASSERT_NE(encapsInfo.encap, nullptr);
    EXPECT_EQ(AddMembersToEncapsInfo(permissions, &encapsInfo, 1), APPSPAWN_ERROR_UTILS_DECODE_JSON_FAIL);
    EXPECT_EQ(encapsInfo.encapsCount, 0u);
    FreeEncapsInfo(&encapsInfo);
    cJSON_Delete(permissions);
}
 
/**
 * @brief 字符串权限取 JSON 数组首元素作为取值，成功时类型为 ENCAPS_CHAR_ARRAY
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_048, TestSize.Level0)
{
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionStrToValue("[\"value\"]", &encap), 0);
    EXPECT_EQ(encap.type, ENCAPS_CHAR_ARRAY);
    EXPECT_EQ(encap.valueLen, 6u);
    ASSERT_NE(encap.value.ptrValue, nullptr);
    EXPECT_STREQ(static_cast<const char *>(encap.value.ptrValue), "value");
    free(encap.value.ptrValue);
}
 
/**
 * @brief 字符串权限取值不是合法 JSON 时返回 APPSPAWN_ERROR_UTILS_CREATE_JSON_FAIL
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_049, TestSize.Level0)
{
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionStrToValue("value", &encap), APPSPAWN_ERROR_UTILS_CREATE_JSON_FAIL);
    EXPECT_EQ(encap.value.ptrValue, nullptr);
}
 
/**
 * @brief 字符串权限取值恰好达到 512 字节上限（4 字节 JSON 包裹加 1 字节结束符）时处理成功
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_050, TestSize.Level0)
{
    const std::string value(ENCAPS_VALUE_LIMIT_BYTES - 5, 'a');
    const std::string text = "[\"" + value + "\"]";
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionStrToValue(text.c_str(), &encap), 0);
    EXPECT_EQ(encap.type, ENCAPS_CHAR_ARRAY);
    EXPECT_EQ(encap.valueLen, value.size() + 1);
    ASSERT_NE(encap.value.ptrValue, nullptr);
    EXPECT_EQ(strlen(static_cast<const char *>(encap.value.ptrValue)), value.size());
    free(encap.value.ptrValue);
}
 
/**
 * @brief int 数组权限按元素顺序拷贝到 encap 中
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_051, TestSize.Level0)
{
    cJSON *json = cJSON_Parse("[7,-3,42]");
    ASSERT_NE(json, nullptr);
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionIntArrayToValue(json->child, &encap, 3), 0);
    EXPECT_EQ(encap.type, ENCAPS_INT_ARRAY);
    EXPECT_EQ(encap.valueLen, sizeof(int) * 3);
    const int *values = static_cast<const int *>(encap.value.ptrValue);
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(values[0], 7);
    EXPECT_EQ(values[1], -3);
    EXPECT_EQ(values[2], 42);
    free(encap.value.ptrValue);
    cJSON_Delete(json);
}
 
/**
 * @brief int 数组元素个数达到 512 字节上限 128 个时处理成功
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_052, TestSize.Level0)
{
    const std::string text = BuildEncapsNumberArray(ENCAPS_INT_ITEMS_LIMIT);
    cJSON *json = cJSON_Parse(text.c_str());
    ASSERT_NE(json, nullptr);
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionIntArrayToValue(json->child, &encap, ENCAPS_INT_ITEMS_LIMIT), 0);
    EXPECT_EQ(encap.valueLen, ENCAPS_VALUE_LIMIT_BYTES);
    free(encap.value.ptrValue);
    cJSON_Delete(json);
}
 
/**
 * @brief int 数组元素个数超过 512 字节上限时返回 APPSPAWN_ARG_INVALID
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_053, TestSize.Level0)
{
    const std::string text = BuildEncapsNumberArray(ENCAPS_INT_ITEMS_LIMIT + 1);
    cJSON *json = cJSON_Parse(text.c_str());
    ASSERT_NE(json, nullptr);
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionIntArrayToValue(json->child, &encap, ENCAPS_INT_ITEMS_LIMIT + 1),
        APPSPAWN_ARG_INVALID);
    EXPECT_EQ(encap.value.ptrValue, nullptr);
    cJSON_Delete(json);
}
 
/**
 * @brief bool 数组权限按元素顺序拷贝为标志位
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_054, TestSize.Level0)
{
    cJSON *json = cJSON_Parse("[true,false,true]");
    ASSERT_NE(json, nullptr);
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionBoolArrayToValue(json->child, &encap, 3), 0);
    EXPECT_EQ(encap.type, ENCAPS_BOOL_ARRAY);
    EXPECT_EQ(encap.valueLen, sizeof(bool) * 3);
    const bool *flags = static_cast<const bool *>(encap.value.ptrValue);
    ASSERT_NE(flags, nullptr);
    EXPECT_TRUE(flags[0]);
    EXPECT_FALSE(flags[1]);
    EXPECT_TRUE(flags[2]);
    free(encap.value.ptrValue);
    cJSON_Delete(json);
}
 
/**
 * @brief bool 数组元素个数达到 512 字节上限时处理成功
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_055, TestSize.Level0)
{
    const std::string text = BuildEncapsBoolArray(ENCAPS_VALUE_LIMIT_BYTES);
    cJSON *json = cJSON_Parse(text.c_str());
    ASSERT_NE(json, nullptr);
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionBoolArrayToValue(json->child, &encap, ENCAPS_VALUE_LIMIT_BYTES), 0);
    EXPECT_EQ(encap.valueLen, ENCAPS_VALUE_LIMIT_BYTES);
    free(encap.value.ptrValue);
    cJSON_Delete(json);
}
 
/**
 * @brief bool 数组元素个数超过 512 字节上限时返回 APPSPAWN_ARG_INVALID
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_056, TestSize.Level0)
{
    const std::string text = BuildEncapsBoolArray(ENCAPS_VALUE_LIMIT_BYTES + 1);
    cJSON *json = cJSON_Parse(text.c_str());
    ASSERT_NE(json, nullptr);
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionBoolArrayToValue(json->child, &encap, ENCAPS_VALUE_LIMIT_BYTES + 1),
        APPSPAWN_ARG_INVALID);
    EXPECT_EQ(encap.value.ptrValue, nullptr);
    cJSON_Delete(json);
}
 
/**
 * @brief bool 权限取值为 false 时类型为 ENCAPS_BOOL 且取值为 0
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_057, TestSize.Level0)
{
    cJSON *json = cJSON_Parse("{\"flag\":false}");
    ASSERT_NE(json, nullptr);
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionItemToEncapsInfo(&encap, json->child), 0);
    EXPECT_EQ(encap.type, ENCAPS_BOOL);
    EXPECT_EQ(encap.value.intValue, static_cast<uint64_t>(0));
    EXPECT_EQ(encap.valueLen, sizeof(bool));
    cJSON_Delete(json);
}
 
/**
 * @brief FreeEncapsInfo 入参为 NULL 或空容器时不产生异常
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_058, TestSize.Level0)
{
    FreeEncapsInfo(nullptr);
    UserEncaps empty = {};
    FreeEncapsInfo(&empty);
    EXPECT_EQ(empty.encap, nullptr);
}
 
/**
 * @brief FreeEncapsInfo 释放数组型取值并把 encap 置为 NULL
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_059, TestSize.Level0)
{
    UserEncaps encapsInfo = {};
    encapsInfo.encap = static_cast<UserEncap *>(calloc(2, sizeof(UserEncap)));
    ASSERT_NE(encapsInfo.encap, nullptr);
    encapsInfo.encap[0].type = ENCAPS_INT_ARRAY;
    encapsInfo.encap[0].value.ptrValue = calloc(2, sizeof(int));
    encapsInfo.encap[1].type = ENCAPS_CHAR_ARRAY;
    encapsInfo.encap[1].value.ptrValue = calloc(2, sizeof(char));
    ASSERT_NE(encapsInfo.encap[0].value.ptrValue, nullptr);
    ASSERT_NE(encapsInfo.encap[1].value.ptrValue, nullptr);
    encapsInfo.encapsCount = 2;
    FreeEncapsInfo(&encapsInfo);
    EXPECT_EQ(encapsInfo.encap, nullptr);
}
 
/**
 * @brief FreeEncapsInfo 不释放标量型取值且保持条目计数不变
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_060, TestSize.Level0)
{
    UserEncaps encapsInfo = {};
    encapsInfo.encap = static_cast<UserEncap *>(calloc(2, sizeof(UserEncap)));
    ASSERT_NE(encapsInfo.encap, nullptr);
    encapsInfo.encap[0].type = ENCAPS_INT;
    encapsInfo.encap[0].value.intValue = 7;
    encapsInfo.encap[1].type = ENCAPS_BOOL;
    encapsInfo.encap[1].value.intValue = 1;
    encapsInfo.encapsCount = 2;
    FreeEncapsInfo(&encapsInfo);
    EXPECT_EQ(encapsInfo.encap, nullptr);
    EXPECT_EQ(encapsInfo.encapsCount, 2u);
}
 
/**
 * @brief 非 native 消息携带 fork 上限时追加 ohos.encaps.fork.count 条目
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_061, TestSize.Level0)
{
    AppSpawnClientHandle clientHandle = nullptr;
    AppSpawnReqMsgHandle reqHandle = 0;
    AppSpawningCtx *property = nullptr;
    UserEncaps encapsInfo = {};
    int ret = -1;
    do {
        ret = AppSpawnClientInit(APPSPAWN_SERVER_NAME, &clientHandle);
        APPSPAWN_CHECK(ret == 0, break, "Failed to create client");
        reqHandle = g_testHelper.CreateMsg(clientHandle, MSG_APP_SPAWN, 0);
        APPSPAWN_CHECK(reqHandle != INVALID_REQ_HANDLE, break, "Failed to create msg");
        const std::string permissions = "{\"name\":\"Permissions\",\"ohos.encaps.count\":1,"
            "\"permissions\":[{\"ohos.permission.bool\":true}]}";
        std::vector<uint8_t> permissionPayload(permissions.begin(), permissions.end());
        permissionPayload.push_back('\0');
        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_JIT_PERMISSIONS,
            permissionPayload.data(), static_cast<uint32_t>(permissionPayload.size()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add permissions");
        const std::string maxChildProcess = "16";  // any plain decimal is accepted
        std::vector<uint8_t> maxChildPayload(maxChildProcess.begin(), maxChildProcess.end());
        maxChildPayload.push_back('\0');
        ret = AppSpawnReqMsgAddExtInfo(reqHandle, MSG_EXT_NAME_MAX_CHILD_PROCCESS_MAX,
            maxChildPayload.data(), static_cast<uint32_t>(maxChildPayload.size()));
        APPSPAWN_CHECK(ret == 0, break, "Failed to add maxChildProcess");
        property = g_testHelper.GetAppProperty(clientHandle, reqHandle);
        APPSPAWN_CHECK_ONLY_EXPER(property != nullptr, break);
        ret = SpawnSetPermissions(property, &encapsInfo);
    } while (0);
 
    EXPECT_EQ(ret, 0);
    ASSERT_NE(encapsInfo.encap, nullptr);
    EXPECT_EQ(encapsInfo.encapsCount, 2u);
    EXPECT_STREQ(encapsInfo.encap[1].key, "ohos.encaps.fork.count");
    EXPECT_EQ(encapsInfo.encap[1].type, ENCAPS_INT);
    EXPECT_EQ(encapsInfo.encap[1].value.intValue, static_cast<uint64_t>(16));
    DeleteAppSpawningCtx(property);
    AppSpawnClientDestroy(clientHandle);
    FreeEncapsInfo(&encapsInfo);
}
 
/**
 * @brief AddPermissionStrToValue 入参为 NULL 时返回 APPSPAWN_ARG_INVALID
 *
 */
HWTEST_F(AppSpawnCommonTest, App_Spawn_Encaps_062, TestSize.Level0)
{
    UserEncap encap = {};
    EXPECT_EQ(AddPermissionStrToValue(nullptr, &encap), APPSPAWN_ARG_INVALID);
    EXPECT_EQ(encap.value.ptrValue, nullptr);
}

}  // namespace OHOS