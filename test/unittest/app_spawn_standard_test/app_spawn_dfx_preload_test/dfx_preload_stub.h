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

#ifndef APPSPAWN_DFX_PRELOAD_STUB_H
#define APPSPAWN_DFX_PRELOAD_STUB_H

namespace OHOS {
/*
 * GetPreloadSoList 测试桩的状态控制：
 * - nullptr          模拟 native_daemon 不可达，查询失败
 * - 空串 ""          查询成功但列表为空
 * - 非空字符串        查询成功，按给定内容填充
 * 含 ".." 的路径由调用方按需构造，用于驱动路径穿越分支。
 */
void SetDfxPreloadSoListStub(const char *soList);
}  // namespace OHOS

#endif  // APPSPAWN_DFX_PRELOAD_STUB_H
