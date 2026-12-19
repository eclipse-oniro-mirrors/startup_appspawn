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

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <set>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "appspawn.h"
#include "appspawn_client.h"
#include "appspawn_manager.h"
#include "appspawn_utils.h"

#ifdef __cplusplus
extern "C" {
#endif
// Exported by appspawn_common.c through APPSPAWN_STATIC, which is empty under APPSPAWN_TEST.
APPSPAWN_STATIC int32_t SetFileDescriptors(const AppSpawnMgr *content, const AppSpawningCtx *property);

// Empty stub: appspawn_adapter.cpp references it, the real one belongs to another module.
void DisallowInternet(void) {}
#ifdef __cplusplus
}
#endif

using namespace testing;
using namespace testing::ext;

namespace {
constexpr const char *TEST_BUNDLE_NAME = "com.example.stdio.redirect.test";
constexpr const char *DEVICE_NULL_PATH = "/dev/null";
constexpr int STDIO_FD_COUNT = 3;
constexpr int ALL_STDIO_IS_DEV_NULL = (1 << STDIO_FD_COUNT) - 1;
constexpr int DUP2_NEVER_FAILS = 0;
constexpr int INJECTED_DUP2_ERRNO = EMFILE;
constexpr int CHILD_EXIT_OK = 0;
constexpr int CHILD_EXIT_REPORT_FAILED = 1;
constexpr int PIPE_READ_END = 0;
constexpr int PIPE_WRITE_END = 1;
constexpr int PIPE_END_COUNT = 2;

// dup2 calls of the whole binary go to __wrap_dup2 (see BUILD.gn). Nothing but the code under
// test calls dup2 while it runs in the forked child, so the counters describe its calls exactly.
int g_dup2Calls = 0;
int g_dup2FailAtCall = DUP2_NEVER_FAILS;
int g_dup2OldFd = -1;
int g_dup2NewFds[STDIO_FD_COUNT] = { -1, -1, -1 };

// Sent by the child through a pipe: the gtest assertions of the parent cannot be used there.
struct ChildReport {
    int32_t ret;
    int dup2Calls;
    int dup2OldFd;
    int dup2NewFds[STDIO_FD_COUNT];
    int lowestFreeFd;
    int leakedDevNullFdCount;
    int stdioIsDevNull;
    int fdListingAvailable;
};
}  // namespace

// __wrap_*/__real_* names are fixed by the linker --wrap contract, so the
// reserved-identifier and naming checks do not apply to them.
// NOLINTBEGIN(bugprone-reserved-identifier, readability-identifier-naming)
extern "C" {
// dup2 as renamed by --wrap=dup2, so that __wrap_dup2 can reach the real implementation.
int __real_dup2(int oldFd, int newFd);

// Records every call and fails the g_dup2FailAtCall-th one with INJECTED_DUP2_ERRNO.
int __wrap_dup2(int oldFd, int newFd)
{
    g_dup2Calls++;
    if (g_dup2OldFd < 0) {
        g_dup2OldFd = oldFd;
    }
    if (g_dup2Calls <= STDIO_FD_COUNT) {
        g_dup2NewFds[g_dup2Calls - 1] = newFd;
    }
    if (g_dup2FailAtCall != DUP2_NEVER_FAILS && g_dup2Calls == g_dup2FailAtCall) {
        errno = INJECTED_DUP2_ERRNO;
        return -1;
    }
    return __real_dup2(oldFd, newFd);
}
}  // extern "C"
// NOLINTEND(bugprone-reserved-identifier, readability-identifier-naming)

namespace {
bool IsDevNull(int fd)
{
    struct stat nullStat = {};
    struct stat fdStat = {};
    if (stat(DEVICE_NULL_PATH, &nullStat) != 0 || fstat(fd, &fdStat) != 0) {
        return false;
    }
    return S_ISCHR(fdStat.st_mode) && fdStat.st_rdev == nullStat.st_rdev;
}

// Collects the descriptors above stderr that refer to /dev/null. The one SetFileDescriptors
// opens must not survive the call, so it must not show up in a list taken afterwards.
bool ListDevNullFds(std::set<int> &devNullFds)
{
    devNullFds.clear();
    DIR *dir = opendir("/proc/self/fd");
    if (dir == nullptr) {
        return false;
    }
    int dirFd = dirfd(dir);
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        char *end = nullptr;
        int fd = static_cast<int>(strtol(entry->d_name, &end, 10));
        if (end == entry->d_name || *end != '\0' || fd <= STDERR_FILENO || fd == dirFd) {
            continue;
        }
        if (IsDevNull(fd)) {
            devNullFds.insert(fd);
        }
    }
    closedir(dir);
    return true;
}

int CountFdsNotIn(const std::set<int> &fds, const std::set<int> &knownFds)
{
    int count = 0;
    for (int fd : fds) {
        if (knownFds.find(fd) == knownFds.end()) {
            count++;
        }
    }
    return count;
}

// The descriptor that open() inside SetFileDescriptors receives: the lowest free one.
int ProbeLowestFreeFd()
{
    int fd = open(DEVICE_NULL_PATH, O_RDWR);
    if (fd < 0) {
        return -1;
    }
    close(fd);
    return fd;
}

void ResetDup2Counters()
{
    g_dup2Calls = 0;
    g_dup2OldFd = -1;
    for (int i = 0; i < STDIO_FD_COUNT; i++) {
        g_dup2NewFds[i] = -1;
    }
}

void WriteAll(int fd, const void *buffer, size_t size)
{
    const char *data = static_cast<const char *>(buffer);
    while (size > 0) {
        ssize_t written = write(fd, data, size);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            _exit(CHILD_EXIT_REPORT_FAILED);
        }
        data += written;
        size -= static_cast<size_t>(written);
    }
}

bool ReadAll(int fd, void *buffer, size_t size)
{
    char *data = static_cast<char *>(buffer);
    while (size > 0) {
        ssize_t received = read(fd, data, size);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (received == 0) {
            return false;  // the child closed the pipe before the report was complete
        }
        data += received;
        size -= static_cast<size_t>(received);
    }
    return true;
}

// pipe() must not hand out stdin/stdout/stderr, which the child would overwrite with its report
// channel: reopen the ones the test runner left closed.
void EnsureStdFdsOpen()
{
    for (int fd = 0; fd < STDIO_FD_COUNT; fd++) {
        if (fcntl(fd, F_GETFD) == -1 && errno == EBADF) {
            // open() takes the lowest free descriptor, which is fd because the lower ones are open.
            if (open(DEVICE_NULL_PATH, O_RDWR) != fd) {
                ADD_FAILURE() << "cannot reopen stdio descriptor " << fd;
            }
        }
    }
}

// Runs in the forked child. SetFileDescriptors re-points stdin/stdout/stderr, which must not
// happen to the test process itself, so its effect stays with the child.
void RunSetFileDescriptorsInChild(const AppSpawnMgr *mgr, const AppSpawningCtx *property, int reportFd,
    bool closeStderr)
{
    if (closeStderr) {
        close(STDERR_FILENO);
    }
    ChildReport report = {};
    report.lowestFreeFd = ProbeLowestFreeFd();
    std::set<int> devNullFdsBefore;
    std::set<int> devNullFdsAfter;
    bool fdListingAvailable = ListDevNullFds(devNullFdsBefore);
    ResetDup2Counters();
    report.ret = SetFileDescriptors(mgr, property);
    report.dup2Calls = g_dup2Calls;
    report.dup2OldFd = g_dup2OldFd;
    for (int i = 0; i < STDIO_FD_COUNT; i++) {
        report.dup2NewFds[i] = g_dup2NewFds[i];
    }
    for (int fd = 0; fd < STDIO_FD_COUNT; fd++) {
        if (IsDevNull(fd)) {
            report.stdioIsDevNull |= (1 << fd);
        }
    }
    fdListingAvailable = ListDevNullFds(devNullFdsAfter) && fdListingAvailable;
    report.fdListingAvailable = fdListingAvailable ? 1 : 0;
    report.leakedDevNullFdCount = CountFdsNotIn(devNullFdsAfter, devNullFdsBefore);
    WriteAll(reportFd, &report, sizeof(report));
    _exit(CHILD_EXIT_OK);
}

// Forks a child that runs SetFileDescriptors with the given failing dup2 call and returns what
// the child observed.
ChildReport RunSetFileDescriptorsInForkedChild(const AppSpawnMgr *mgr, const AppSpawningCtx *property,
    int dup2FailAtCall, bool closeStderr)
{
    ChildReport report = {};
    int reportPipe[PIPE_END_COUNT] = { -1, -1 };
    if (pipe(reportPipe) != 0) {
        ADD_FAILURE() << "pipe failed, errno " << errno;
        return report;
    }
    g_dup2FailAtCall = dup2FailAtCall;
    pid_t pid = fork();
    int forkErrno = errno;
    if (pid == 0) {
        close(reportPipe[PIPE_READ_END]);
        RunSetFileDescriptorsInChild(mgr, property, reportPipe[PIPE_WRITE_END], closeStderr);
    }
    g_dup2FailAtCall = DUP2_NEVER_FAILS;
    close(reportPipe[PIPE_WRITE_END]);
    if (pid < 0) {
        close(reportPipe[PIPE_READ_END]);
        ADD_FAILURE() << "fork failed, errno " << forkErrno;
        return report;
    }
    bool reportReceived = ReadAll(reportPipe[PIPE_READ_END], &report, sizeof(report));
    close(reportPipe[PIPE_READ_END]);
    int status = 0;
    waitpid(pid, &status, 0);
    EXPECT_TRUE(WIFEXITED(status)) << "child status " << status;
    EXPECT_EQ(WEXITSTATUS(status), CHILD_EXIT_OK);
    EXPECT_TRUE(reportReceived) << "the child did not report";
    return report;
}
}  // namespace

class AppSpawnStdioRedirectTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}

    void SetUp() override
    {
        EnsureStdFdsOpen();
        // Opens the hilog channel before forking: logging inside SetFileDescriptors must not take
        // a descriptor in the child that the assertions expect to be used otherwise.
        APPSPAWN_LOGI("AppSpawnStdioRedirectTest start");
        mgr_ = CreateAppSpawnMgr(MODE_FOR_APP_SPAWN);
        ASSERT_NE(mgr_, nullptr);
        property_ = CreateAppSpawningCtx();
        ASSERT_NE(property_, nullptr);
        ASSERT_TRUE(PrepareAppSpawnContext());
    }

    void TearDown() override
    {
        if (property_ != nullptr) {
            DeleteAppSpawningCtx(property_);
            property_ = nullptr;
        }
        if (mgr_ != nullptr) {
            DeleteAppSpawnMgr(mgr_);
            mgr_ = nullptr;
        }
    }

protected:
    // Decodes a real spawn request into the spawning context, so ResolvePolicy sees a message.
    bool PrepareAppSpawnContext()
    {
        AppSpawnReqMsgHandle req = INVALID_REQ_HANDLE;
        if (AppSpawnReqMsgCreate(MSG_APP_SPAWN, TEST_BUNDLE_NAME, &req) != 0) {
            return false;
        }
        bool decoded = DecodeRequest(req);
        AppSpawnReqMsgFree(req);
        return decoded;
    }

    bool DecodeRequest(AppSpawnReqMsgHandle req)
    {
        const auto *reqNode = static_cast<const AppSpawnReqMsgNode *>(req);
        uint32_t received = 0;
        uint32_t remainder = 0;
        for (const ListNode *node = reqNode->msgBlocks.next; node != &reqNode->msgBlocks; node = node->next) {
            const auto *block = ListEntry(node, AppSpawnMsgBlock, node);
            if (GetAppSpawnMsgFromBuffer(block->buffer, block->currentIndex, &property_->message, &received,
                &remainder) != 0 || remainder != 0) {
                return false;
            }
        }
        return received == reqNode->msg->msgLen && DecodeAppSpawnMsg(property_->message) == 0;
    }

    // Runs the call with the dup2FailAtCall-th dup2 failing. The /dev/null descriptor must be
    // closed on that error path, and the redirects after the failing one must be skipped.
    void ExpectDevNullFdClosedWhenDup2Fails(int dup2FailAtCall)
    {
        ChildReport report = RunSetFileDescriptorsInForkedChild(mgr_, property_, dup2FailAtCall, false);
        ASSERT_GT(report.lowestFreeFd, STDERR_FILENO);  // 0/1/2 are taken, so open() returns a higher one
        EXPECT_EQ(report.ret, static_cast<int32_t>(-INJECTED_DUP2_ERRNO));
        EXPECT_EQ(report.dup2Calls, dup2FailAtCall);
        EXPECT_EQ(report.dup2OldFd, report.lowestFreeFd);
        for (int i = 0; i < dup2FailAtCall; i++) {
            EXPECT_EQ(report.dup2NewFds[i], i) << "redirect number " << i;
        }
        EXPECT_EQ(report.fdListingAvailable, 1);
        EXPECT_EQ(report.leakedDevNullFdCount, 0);
    }

    AppSpawnMgr *mgr_ = nullptr;
    AppSpawningCtx *property_ = nullptr;
};

/*
 * @tc.name: AppSpawn_StdioRedirect_Success_001
 * @tc.desc: Every dup2 succeeds: stdin, stdout and stderr point to /dev/null in this order and
 *           the descriptor opened for the redirection is closed again.
 */
HWTEST_F(AppSpawnStdioRedirectTest, AppSpawn_StdioRedirect_Success_001, TestSize.Level0)
{
    ChildReport report = RunSetFileDescriptorsInForkedChild(mgr_, property_, DUP2_NEVER_FAILS, false);
    ASSERT_GT(report.lowestFreeFd, STDERR_FILENO);  // 0/1/2 are taken, so open() returns a higher one
    EXPECT_EQ(report.ret, 0);
    EXPECT_EQ(report.dup2Calls, STDIO_FD_COUNT);
    EXPECT_EQ(report.dup2OldFd, report.lowestFreeFd);
    for (int i = 0; i < STDIO_FD_COUNT; i++) {
        EXPECT_EQ(report.dup2NewFds[i], i) << "redirect number " << i;
    }
    EXPECT_EQ(report.stdioIsDevNull, ALL_STDIO_IS_DEV_NULL);
    EXPECT_EQ(report.fdListingAvailable, 1);
    EXPECT_EQ(report.leakedDevNullFdCount, 0);
}

/*
 * @tc.name: AppSpawn_StdioRedirect_StdinFails_002
 * @tc.desc: dup2 onto stdin fails: -errno is returned after one dup2 call and the /dev/null
 *           descriptor is closed (issue #2293).
 */
HWTEST_F(AppSpawnStdioRedirectTest, AppSpawn_StdioRedirect_StdinFails_002, TestSize.Level0)
{
    ExpectDevNullFdClosedWhenDup2Fails(1);
}

/*
 * @tc.name: AppSpawn_StdioRedirect_StdoutFails_003
 * @tc.desc: dup2 onto stdout fails: -errno is returned after two dup2 calls and the /dev/null
 *           descriptor is closed (issue #2293).
 */
HWTEST_F(AppSpawnStdioRedirectTest, AppSpawn_StdioRedirect_StdoutFails_003, TestSize.Level0)
{
    ExpectDevNullFdClosedWhenDup2Fails(2);
}

/*
 * @tc.name: AppSpawn_StdioRedirect_StderrFails_004
 * @tc.desc: dup2 onto stderr fails: -errno is returned after three dup2 calls and the /dev/null
 *           descriptor is closed (issue #2293).
 */
HWTEST_F(AppSpawnStdioRedirectTest, AppSpawn_StdioRedirect_StderrFails_004, TestSize.Level0)
{
    ExpectDevNullFdClosedWhenDup2Fails(3);
}

/*
 * @tc.name: AppSpawn_StdioRedirect_ClosedStderr_005
 * @tc.desc: stderr is closed before the call: open() returns STDERR_FILENO itself, all three
 *           standard descriptors are redirected and nothing is left open above stderr.
 */
HWTEST_F(AppSpawnStdioRedirectTest, AppSpawn_StdioRedirect_ClosedStderr_005, TestSize.Level0)
{
    ChildReport report = RunSetFileDescriptorsInForkedChild(mgr_, property_, DUP2_NEVER_FAILS, true);
    ASSERT_EQ(report.lowestFreeFd, STDERR_FILENO);
    EXPECT_EQ(report.ret, 0);
    EXPECT_EQ(report.dup2Calls, STDIO_FD_COUNT);
    EXPECT_EQ(report.dup2OldFd, STDERR_FILENO);
    for (int i = 0; i < STDIO_FD_COUNT; i++) {
        EXPECT_EQ(report.dup2NewFds[i], i) << "redirect number " << i;
    }
    EXPECT_EQ(report.stdioIsDevNull, ALL_STDIO_IS_DEV_NULL);
    EXPECT_EQ(report.fdListingAvailable, 1);
    EXPECT_EQ(report.leakedDevNullFdCount, 0);
}
