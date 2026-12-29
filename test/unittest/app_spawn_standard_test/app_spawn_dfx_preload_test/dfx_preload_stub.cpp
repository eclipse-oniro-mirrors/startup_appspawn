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

#include "dfx_preload_stub.h"

#include <cstddef>
#include <cstring>

#include "securec.h"

namespace {
constexpr size_t DFX_STUB_SO_LIST_LEN = 256;
bool g_stubFail = true;
char g_stubSoList[DFX_STUB_SO_LIST_LEN] = {0};
}  // namespace

/* 签名与 preload_client.h 的 GetPreloadSoList 一致（extern "C"）；
 * 由测试目标 defines 的 GetPreloadSoList=GetPreloadSoListStub 编译期替换接管调用点 */
extern "C" bool GetPreloadSoListStub(const char *appName, char *buf, size_t len)
{
    (void)appName;
    if (g_stubFail || buf == nullptr || len == 0 || strlen(g_stubSoList) >= len) {
        return false;
    }
    return strcpy_s(buf, len, g_stubSoList) == 0;
}

namespace OHOS {
void SetDfxPreloadSoListStub(const char *soList)
{
    if (soList == nullptr) {
        g_stubFail = true;
        g_stubSoList[0] = '\0';
        return;
    }
    if (strcpy_s(g_stubSoList, sizeof(g_stubSoList), soList) != 0) {
        /* 输入超长（>=256字节缓冲）：桩退化为查询失败，避免半写状态 */
        g_stubFail = true;
        g_stubSoList[0] = '\0';
        return;
    }
    g_stubFail = false;
}
}  // namespace OHOS
