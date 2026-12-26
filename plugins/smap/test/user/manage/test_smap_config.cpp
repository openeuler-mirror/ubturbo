/*
 * Description: smap smap config ut code
 * Create: 2025-04-06
 */

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include "gtest/gtest.h"
#include "mockcpp/mokc.h"

#include "securec.h"
#include "manage/manage.h"
#include "manage/node_matrix.h"
#include "advanced-strategy/scene.h"
#include "manage/smap_config.h"

using namespace std;

// Test-only compat: old compile-time NUMA constants (8 local + 18 remote)
#define OLD_REMOTE_NUMA_NUM 18
#define OLD_REMOTE_NUMA_BITS 18
#define OLD_LOCAL_NUMA_NUM 8
#define OLD_LOCAL_NUMA_BITS 8
#define OLD_MAX_NODES (OLD_LOCAL_NUMA_NUM + OLD_REMOTE_NUMA_NUM)

static ProcessAttr *PmHeadAttr(struct ProcessManager *pm)
{
    for (int i = 0; i < MAX_PID_SLOTS; i++) {
        if (pm->slots[i].attr != nullptr) {
            return pm->slots[i].attr;
        }
    }
    return nullptr;
}

static ProcessAttr *PmNthAttr(struct ProcessManager *pm, int n)
{
    int count = 0;
    for (int i = 0; i < MAX_PID_SLOTS; i++) {
        if (pm->slots[i].attr != nullptr) {
            if (count == n) {
                return pm->slots[i].attr;
            }
            count++;
        }
    }
    return nullptr;
}

/* 按运行期 cap 构造一条 V3 序列化记录（定长头 + 变长位图 + 目标数组），返回记录字节数 */
static size_t BuildV3Record(char *buf, pid_t pid, uint8_t scanType, uint8_t type, uint8_t state,
                            uint8_t migrateMode, uint32_t scanTime, const int *bits, int nrBits,
                            const struct PersistRemoteTarget *targets, int nrTargets)
{
    uint32_t nrWords = NumaWordsForCap();
    struct ProcessPayloadHeader *h = reinterpret_cast<struct ProcessPayloadHeader *>(buf);
    h->pid = pid;
    h->scanType = scanType;
    h->type = type;
    h->state = state;
    h->migrateMode = migrateMode;
    h->srcNid = NUMA_NO_NODE;
    h->scanTime = scanTime;
    h->duration = 0;
    h->nrWords = nrWords;
    h->count = nrTargets;
    h->ignoreRemoteCapacity = 0;

    unsigned long *wordBuf = reinterpret_cast<unsigned long *>(buf + CONFIG_PROC_HEADER_LEN);
    for (int i = 0; i < nrBits; i++) {
        wordBuf[NID_WORD(bits[i])] |= NID_MASK(bits[i]);
    }
    struct PersistRemoteTarget *t = reinterpret_cast<struct PersistRemoteTarget *>(wordBuf + nrWords);
    for (int i = 0; i < nrTargets; i++) {
        t[i] = targets[i];
    }
    return CONFIG_PROC_HEADER_LEN + (size_t)nrWords * sizeof(unsigned long) +
           (size_t)nrTargets * sizeof(struct PersistRemoteTarget);
}

class SmapConfigTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        cout << "[Phase SetUp Begin]" << endl;
        cout << "[Phase SetUp End]" << endl;
    }
    void TearDown() override
    {
        cout << "[Phase TearDown Begin]" << endl;
        GlobalMockObject::verify();
        cout << "[Phase TearDown End]" << endl;
    }
};

extern "C" size_t CalcNumaPayloadNum(void);
TEST_F(SmapConfigTest, TestCalcNumaPayloadNum)
{
    int ret;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(2));
    ret = CalcNumaPayloadNum();
    EXPECT_EQ(2 * SMAP_MAX_NUMNODES + SMAP_MAX_NUMNODES, ret);
}

extern "C" size_t CalcNumaPayloadLen(void);
TEST_F(SmapConfigTest, TestCalcNumaPayloadLen)
{
    int ret;
    int nr = 2;
    MOCKER(CalcNumaPayloadNum).stubs().will(returnValue(nr));
    ret = CalcNumaPayloadLen();
    EXPECT_EQ(nr * CONFIG_NUMA_LEN, ret);
}

extern "C" size_t CalcNumaConfigLen(void);
TEST_F(SmapConfigTest, TestCalcNumaConfigLen)
{
    int ret;
    int len = 10;
    MOCKER(CalcNumaPayloadLen).stubs().will(returnValue(len));
    ret = CalcNumaConfigLen();
    EXPECT_EQ(len + PAYLOAD_HEADER_LEN, ret);
}

extern "C" size_t CalcProcessConfigLen(size_t payloadBytes);
TEST_F(SmapConfigTest, TestCalcProcessConfigLen)
{
    size_t ret;
    size_t payloadBytes = 64;

    ret = CalcProcessConfigLen(0);
    EXPECT_EQ(PAYLOAD_HEADER_LEN, ret);

    ret = CalcProcessConfigLen(payloadBytes);
    EXPECT_EQ(PAYLOAD_HEADER_LEN + payloadBytes, ret);
}

extern "C" size_t GetProcessConfigLen(struct PayloadHeader *header);
TEST_F(SmapConfigTest, TestGetProcessConfigLen)
{
    int ret;
    struct PayloadHeader header = {.len = 20};

    ret = GetProcessConfigLen(&header);
    EXPECT_EQ(header.len + PAYLOAD_HEADER_LEN, ret);
}

extern "C" size_t CalcConfigLen(int nrProcess);
TEST_F(SmapConfigTest, TestCalcConfigLen)
{
    int ret;
    int nrProcess = 2;
    int numaConfigLen = 20;
    int processConfigLen = 30;

    MOCKER(CalcNumaConfigLen).stubs().will(returnValue(numaConfigLen));
    MOCKER(CalcProcessConfigLen).stubs().will(returnValue(processConfigLen));
    ret = CalcConfigLen(nrProcess);
    EXPECT_EQ(CONFIG_HEADER_LEN + numaConfigLen + processConfigLen, ret);
}

extern "C" char *JumpToNumaConfig(char *base);
TEST_F(SmapConfigTest, TestJumpToNumaConfig)
{
    char addr;
    char *ret;

    ret = JumpToNumaConfig(&addr);
    EXPECT_EQ(&addr + CONFIG_HEADER_LEN, ret);
}

extern "C" char *JumpToNumaPayload(char *numaBase);
TEST_F(SmapConfigTest, TestJumpToNumaPayload)
{
    char addr;
    char *ret;

    ret = JumpToNumaPayload(&addr);
    EXPECT_EQ(&addr + PAYLOAD_HEADER_LEN, ret);
}

extern "C" char *JumpToProcessConfig(char *base);
TEST_F(SmapConfigTest, TestJumpToProcessConfig)
{
    size_t numaConfigLen = 20;
    char addr;
    char *ret;

    MOCKER(JumpToNumaConfig).stubs().will(returnValue(&addr));
    MOCKER(CalcNumaConfigLen).stubs().will(returnValue(numaConfigLen));
    ret = JumpToProcessConfig(&addr);
    EXPECT_EQ(&addr + numaConfigLen, ret);
}

extern "C" int RemoveConfig(void);
extern "C" int OpenConfig(void);
extern "C" char *JumpToProcessPayload(char *processBase);
TEST_F(SmapConfigTest, TestJumpToProcessPayload)
{
    char addr;
    char *ret;

    ret = JumpToProcessPayload(&addr);
    EXPECT_EQ(&addr + PAYLOAD_HEADER_LEN, ret);
}

extern "C" bool DoesConfigExist(void);
TEST_F(SmapConfigTest, TestDoesConfigExist)
{
    bool ret;

    MOCKER(access).stubs().will(returnValue(NORMAL_ERR));
    ret = DoesConfigExist();
    EXPECT_FALSE(ret);

    GlobalMockObject::verify();
    MOCKER(access).stubs().will(returnValue(0));
    ret = DoesConfigExist();
    EXPECT_TRUE(ret);
}

extern "C" int RemoveConfig(void);
TEST_F(SmapConfigTest, TestRemoveConfig)
{
    int ret;

    MOCKER(unlink).stubs().will(returnValue(NORMAL_ERR));
    errno = EINVAL;
    ret = RemoveConfig();
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    MOCKER(unlink).stubs().will(returnValue(NORMAL_ERR));
    errno = ENOENT;
    ret = RemoveConfig();
    EXPECT_EQ(0, ret);
}

extern "C" int OpenConfig(void);
TEST_F(SmapConfigTest, TestOpenConfig)
{
    int ret;

    MOCKER(reinterpret_cast<int (*)(const char *, int)>(open)).stubs().will(returnValue(-1));
    errno = EINVAL;
    ret = OpenConfig();
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    /* 正常路径：open 返回真实临时文件 fd，fstat/fchmod 走真实系统调用 */
    char okPath[] = "/tmp/smap_config_ut_XXXXXX";
    int okFd = mkstemp(okPath);
    ASSERT_GE(okFd, 0);
    ASSERT_EQ(0, fchmod(okFd, 0644));
    MOCKER(reinterpret_cast<int (*)(const char *, int)>(open)).stubs().will(returnValue(okFd));
    ret = OpenConfig();
    EXPECT_EQ(okFd, ret);
    struct stat st;
    ASSERT_EQ(0, fstat(okFd, &st));
    EXPECT_EQ(static_cast<unsigned int>(SMAP_CONFIG_MODE), static_cast<unsigned int>(st.st_mode & 0777));
    close(okFd);
    unlink(okPath);

    GlobalMockObject::verify();
    /* 非普通文件必须拒绝（fd 由 OpenConfig 内部关闭） */
    int pipeFd[2];
    ASSERT_EQ(0, pipe(pipeFd));
    MOCKER(reinterpret_cast<int (*)(const char *, int)>(open)).stubs().will(returnValue(pipeFd[0]));
    ret = OpenConfig();
    EXPECT_EQ(-EPERM, ret);
    close(pipeFd[1]);

    GlobalMockObject::verify();
    /* 属主非当前 euid（文件被其他用户抢占）必须拒绝 */
    char ownerPath[] = "/tmp/smap_config_ut_XXXXXX";
    int ownerFd = mkstemp(ownerPath);
    ASSERT_GE(ownerFd, 0);
    struct stat ownerSt;
    ASSERT_EQ(0, fstat(ownerFd, &ownerSt));
    MOCKER(reinterpret_cast<int (*)(const char *, int)>(open)).stubs().will(returnValue(ownerFd));
    MOCKER(geteuid).stubs().will(returnValue(static_cast<uid_t>(ownerSt.st_uid + 1)));
    ret = OpenConfig();
    EXPECT_EQ(-EPERM, ret);
    unlink(ownerPath);

    GlobalMockObject::verify();
    /* 权限纠正失败 */
    char chmodPath[] = "/tmp/smap_config_ut_XXXXXX";
    int chmodFd = mkstemp(chmodPath);
    ASSERT_GE(chmodFd, 0);
    MOCKER(reinterpret_cast<int (*)(const char *, int)>(open)).stubs().will(returnValue(chmodFd));
    MOCKER(fchmod).stubs().will(returnValue(-1));
    errno = EPERM;
    ret = OpenConfig();
    EXPECT_EQ(-EPERM, ret);
    unlink(chmodPath);
}

extern "C" int RemoveAndOpenConfig(bool remove);
TEST_F(SmapConfigTest, TestRemoveAndOpenConfig)
{
    int ret;

    MOCKER(RemoveConfig).expects(once()).will(returnValue(0));
    MOCKER(OpenConfig).stubs().will(returnValue(0));
    ret = RemoveAndOpenConfig(true);
    EXPECT_EQ(0, ret);
}

TEST_F(SmapConfigTest, TestRemoveAndOpenConfigTwo)
{
    int ret;

    MOCKER(RemoveConfig).stubs().will(returnValue(-EINVAL));
    ret = RemoveAndOpenConfig(true);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    MOCKER(RemoveConfig).stubs().will(returnValue(0));
    MOCKER(OpenConfig).stubs().will(returnValue(-ENOENT));
    ret = RemoveAndOpenConfig(true);
    EXPECT_EQ(-ENOENT, ret);
}

extern "C" int TruncateConfig(int fd, size_t len);
TEST_F(SmapConfigTest, TestTruncateConfig)
{
    int ret;
    int fd;
    size_t len;

    MOCKER(ftruncate).stubs().will(returnValue(NORMAL_ERR));
    errno = EINVAL;
    ret = TruncateConfig(fd, len);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    MOCKER(ftruncate).stubs().will(returnValue(0));
    ret = TruncateConfig(fd, len);
    EXPECT_EQ(0, ret);
}

extern "C" char *MapConfig(int fd, size_t len, int prot, int flags);
TEST_F(SmapConfigTest, TestMapConfig)
{
    char *ret;
    char addr;
    int fd;
    size_t len;
    int prot;
    int flags;

    MOCKER(mmap).stubs().will(returnValue(MAP_FAILED));
    ret = MapConfig(fd, len, prot, flags);
    EXPECT_EQ(nullptr, ret);

    GlobalMockObject::verify();
    MOCKER(mmap).stubs().will(returnValue(reinterpret_cast<void *>(&addr)));
    ret = MapConfig(fd, len, prot, flags);
    EXPECT_EQ(&addr, ret);
}

extern "C" void WriteRunMode(char *addr, RunMode mode);
TEST_F(SmapConfigTest, TestWriteRunMode)
{
    struct SmapConfigHeader header = {.runMode = WATERLINE_MODE};
    RunMode runMode = MEM_POOL_MODE;
    WriteRunMode((char *)&header, runMode);
    EXPECT_EQ(header.runMode, runMode);
}

extern "C" void WriteHeader(char *addr, RunMode mode, size_t len);
TEST_F(SmapConfigTest, TestWriteHeader)
{
    int ret;
    RunMode runMode = MEM_POOL_MODE;
    size_t len = 20;
    struct SmapConfigHeader header = {0};

    ASSERT_EQ(0, header.ver);
    ASSERT_EQ(0, header.headerLen);
    ASSERT_EQ(0, header.totalLen);
    WriteHeader((char *)&header, runMode, len);
    EXPECT_EQ(SMAP_CONFIG_VER, header.ver);
    EXPECT_EQ(runMode, header.runMode);
    EXPECT_EQ(CONFIG_HEADER_LEN, header.headerLen);
    EXPECT_EQ(len, header.totalLen);
}

extern "C" char *JumpToNumaPayload(char *numaBase);
extern "C" void WriteNumaConfig(char *base);
TEST_F(SmapConfigTest, TestWriteNumaConfig)
{
    int ret;
    int nrLocal = 4;
    struct PayloadHeader header;
    struct ProcessManager manager; memset(&manager, 0, sizeof(manager));
    manager.remoteNumaInfo.privateSize =
        (uint64_t *)calloc(NM_COUNT(nrLocal), sizeof(uint64_t));
    manager.remoteNumaInfo.privateUsedInfo =
        (struct RemoteNumaUsedInfo *)calloc(NM_COUNT(nrLocal), sizeof(struct RemoteNumaUsedInfo));
    ASSERT_NE(nullptr, manager.remoteNumaInfo.privateSize);
    ASSERT_NE(nullptr, manager.remoteNumaInfo.privateUsedInfo);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 0) = 128;
    struct NumaPayload *payload =
        (struct NumaPayload *)calloc((nrLocal + 1) * SMAP_MAX_NUMNODES, sizeof(*payload));

    ASSERT_NE(nullptr, payload);

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(JumpToNumaPayload).stubs().will(returnValue(reinterpret_cast<char *>(payload)));
    WriteNumaConfig((char *)&header);
    EXPECT_EQ(128, payload[0].size);
    free(payload);
    free(manager.remoteNumaInfo.privateSize);
    free(manager.remoteNumaInfo.privateUsedInfo);
    manager.remoteNumaInfo.privateSize = nullptr;
    manager.remoteNumaInfo.privateUsedInfo = nullptr;
}

extern "C" void UnmapConfig(char *addr, size_t len);
extern "C" void WriteEmptyProcessConfigs(char *base);
extern "C" int InitSmapConfig(int fd);
TEST_F(SmapConfigTest, TestInitSmapConfigErrOne)
{
    int ret;
    int fd;
    char addr;

    MOCKER(TruncateConfig).stubs().will(returnValue(-ENOENT));
    MOCKER(MapConfig).stubs().will(returnValue(&addr));
    ret = InitSmapConfig(fd);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestInitSmapConfigErrTwo)
{
    int ret;
    int fd;
    char addr;

    MOCKER(TruncateConfig).stubs().will(returnValue(0));
    MOCKER(MapConfig).stubs().will(returnValue(static_cast<char *>(nullptr)));
    ret = InitSmapConfig(fd);
    EXPECT_EQ(-EBADF, ret);
}

TEST_F(SmapConfigTest, TestInitSmapConfig)
{
    int ret;
    int fd;
    char addr;

    MOCKER(TruncateConfig).stubs().will(returnValue(0));
    MOCKER(MapConfig).stubs().will(returnValue(&addr));
    MOCKER(WriteHeader).stubs().will(ignoreReturnValue());
    MOCKER(WriteNumaConfig).stubs().will(ignoreReturnValue());
    MOCKER(WriteEmptyProcessConfigs).stubs().will(ignoreReturnValue());
    MOCKER(UnmapConfig).stubs().will(ignoreReturnValue());
    ret = InitSmapConfig(fd);
    EXPECT_EQ(0, ret);
}

extern "C" bool IsConfigHeaderValid(struct SmapConfigHeader *header);
TEST_F(SmapConfigTest, TestIsConfigHeaderValid)
{
    bool ret;
    size_t numaConfigLen = 20;
    size_t minLen = CONFIG_HEADER_LEN + numaConfigLen;
    struct SmapConfigHeader header = {.ver = SMAP_CONFIG_VER, .headerLen = CONFIG_HEADER_LEN, .totalLen = minLen};

    MOCKER(CalcNumaConfigLen).stubs().will(returnValue(numaConfigLen));
    ret = IsConfigHeaderValid(&header);
    EXPECT_TRUE(ret);

    header.totalLen--;
    ret = IsConfigHeaderValid(&header);
    EXPECT_FALSE(ret);
}

TEST_F(SmapConfigTest, TestIsConfigHeaderInValid)
{
    bool ret;
    struct SmapConfigHeader header = {.ver = 0};
    ret = IsConfigHeaderValid(&header);
    EXPECT_FALSE(ret);
}

extern "C" bool IsRunModeValid(RunMode runMode);
TEST_F(SmapConfigTest, TestIsConfigHeaderValidTwo)
{
    bool ret;
    struct SmapConfigHeader header = {.ver = SMAP_CONFIG_VER};
    MOCKER(IsRunModeValid).stubs().will(returnValue(false));
    ret = IsConfigHeaderValid(&header);
    EXPECT_FALSE(ret);

    GlobalMockObject::verify();
    MOCKER(IsRunModeValid).stubs().will(returnValue(true));
    header.headerLen = CONFIG_HEADER_LEN;
    ret = IsConfigHeaderValid(&header);
    EXPECT_FALSE(ret);
}

extern "C" void ReadHeader(char *addr, struct SmapConfigHeader *header);
TEST_F(SmapConfigTest, TestReadHeader)
{
    struct SmapConfigHeader src = {
        .ver = SMAP_CONFIG_VER, .runMode = MEM_POOL_MODE, .headerLen = CONFIG_HEADER_LEN, .totalLen = 30};
    struct SmapConfigHeader dest = {0};

    ReadHeader((char *)&src, &dest);
    EXPECT_EQ(src.ver, dest.ver);
    EXPECT_EQ(src.runMode, dest.runMode);
    EXPECT_EQ(src.headerLen, dest.headerLen);
    EXPECT_EQ(src.totalLen, dest.totalLen);
}

extern "C" int ParseHeader(int fd, struct SmapConfigHeader *header);
TEST_F(SmapConfigTest, TestParseHeader)
{
    int ret;
    int fd;
    struct SmapConfigHeader header;
    char addr;

    MOCKER(MapConfig).stubs().will(returnValue(static_cast<char *>(nullptr)));
    ret = ParseHeader(fd, &header);
    EXPECT_EQ(-EBADF, ret);

    GlobalMockObject::verify();
    MOCKER(MapConfig).stubs().will(returnValue(&addr));
    MOCKER(ReadHeader).stubs().will(ignoreReturnValue());
    MOCKER(IsConfigHeaderValid).stubs().will(returnValue(true));
    MOCKER(UnmapConfig).expects(once());
    ret = ParseHeader(fd, &header);
    EXPECT_EQ(0, ret);
}

extern "C" bool IsRunModeValid(RunMode runMode);
TEST_F(SmapConfigTest, TestIsRunModeValidErr)
{
    int ret;
    int runMode = -1;

    ret = IsRunModeValid((RunMode)runMode);
    EXPECT_FALSE(ret);

    runMode = MAX_RUN_MODE;
    ret = IsRunModeValid((RunMode)runMode);
    EXPECT_FALSE(ret);
}

TEST_F(SmapConfigTest, TestIsRunModeValidNormal)
{
    int ret;
    int runMode = WATERLINE_MODE;

    ret = IsRunModeValid((RunMode)runMode);
    EXPECT_TRUE(ret);

    runMode = MEM_POOL_MODE;
    ret = IsRunModeValid((RunMode)runMode);
    EXPECT_TRUE(ret);
}

extern "C" void RecoverRunMode(RunMode runMode);
TEST_F(SmapConfigTest, TestRecoverRunMode)
{
    RunMode runMode = MEM_POOL_MODE;

    RecoverRunMode(runMode);
    EXPECT_EQ(runMode, GetRunMode());
    EXPECT_EQ(runMode == WATERLINE_MODE, GetAdaptMem());
}

extern "C" size_t CalcNumaPayloadLen(void);
extern "C" size_t CalcNumaConfigLen(void);
extern "C" bool IsNumaConfigValid(char *numaBase, size_t totalLen);
TEST_F(SmapConfigTest, TestIsNumaConfigValid)
{
    bool ret;
    size_t totalLen;
    size_t numaPayloadLen = 32;
    struct PayloadHeader header = {0};

    header.len = (uint32_t)numaPayloadLen;
    totalLen = (size_t)numaPayloadLen + PAYLOAD_HEADER_LEN + CONFIG_HEADER_LEN;
    MOCKER(CalcNumaPayloadLen).stubs().will(returnValue(numaPayloadLen));
    MOCKER(CalcNumaConfigLen).stubs().will(returnValue(numaPayloadLen + PAYLOAD_HEADER_LEN));
    ret = IsNumaConfigValid((char *)&header, totalLen);
    EXPECT_TRUE(ret);

    header.len--;
    ret = IsNumaConfigValid((char *)&header, totalLen);
    EXPECT_FALSE(ret);
}

extern "C" int RecoverNumaConfig(char *numaBase);
TEST_F(SmapConfigTest, TestRecoverNumaConfig)
{
    int ret;
    int nrLocal = 2;
    int local1 = 0;
    int local2 = 1;
    int remote1 = 5;
    int remote2 = 7;
    char numaBase;
    struct ProcessManager manager; memset(&manager, 0, sizeof(manager));
    manager.remoteNumaInfo.privateSize =
        (uint64_t *)calloc(NM_COUNT(nrLocal), sizeof(uint64_t));
    manager.remoteNumaInfo.privateUsedInfo =
        (struct RemoteNumaUsedInfo *)calloc(NM_COUNT(nrLocal), sizeof(struct RemoteNumaUsedInfo));
    ASSERT_NE(nullptr, manager.remoteNumaInfo.privateSize);
    ASSERT_NE(nullptr, manager.remoteNumaInfo.privateUsedInfo);
    struct NumaPayload *payload =
        (struct NumaPayload *)calloc((nrLocal + 1) * SMAP_MAX_NUMNODES, sizeof(*payload));
    ASSERT_NE(nullptr, payload);
    payload[local1 * SMAP_MAX_NUMNODES + remote1].size = 1024; // local1-remote1 has 1024MB
    payload[local2 * SMAP_MAX_NUMNODES + remote2].size = 512; // local2-remote2 has 512MB

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    MOCKER(JumpToNumaPayload).stubs().will(returnValue(reinterpret_cast<char *>(payload)));
    ret = RecoverNumaConfig(&numaBase);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1024U, NM_AT(manager.remoteNumaInfo.privateSize, local1, remote1));
    EXPECT_EQ(512U, NM_AT(manager.remoteNumaInfo.privateSize, local2, remote2));
    EXPECT_EQ(0U, NM_AT(manager.remoteNumaInfo.privateSize, local1, remote2));
    free(payload);
    free(manager.remoteNumaInfo.privateSize);
    free(manager.remoteNumaInfo.privateUsedInfo);
    manager.remoteNumaInfo.privateSize = nullptr;
    manager.remoteNumaInfo.privateUsedInfo = nullptr;
}

extern "C" void WriteOneNumaConfig(char *numaBase, struct NumaPayload *np);
TEST_F(SmapConfigTest, TestWriteOneNumaConfig)
{
    int nrLocal = 2;
    int index;
    uint8_t localNid = 1;
    uint8_t remoteNid = 6;
    uint32_t size = 128;
    char numaBase;
    struct NumaPayload np = {.local = localNid, .remote = remoteNid, .size = size};
    struct NumaPayload *payload;

    payload = (struct NumaPayload *)calloc((nrLocal + 1) * SMAP_MAX_NUMNODES, sizeof(*payload));
    ASSERT_NE(nullptr, payload);
    for (int i = 0; i < nrLocal; i++) {
        for (int j = 0; j < SMAP_MAX_NUMNODES; j++) {
            payload[i * SMAP_MAX_NUMNODES + j].local = i;
            payload[i * SMAP_MAX_NUMNODES + j].remote = j;
            payload[i * SMAP_MAX_NUMNODES + j].size = 0;
        }
    }
    index = localNid * SMAP_MAX_NUMNODES + remoteNid;
    ASSERT_EQ(0, payload[index].size);

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    MOCKER(JumpToNumaPayload).stubs().will(returnValue(reinterpret_cast<char *>(payload)));
    WriteOneNumaConfig(&numaBase, &np);
    EXPECT_EQ(size, payload[index].size);

    free(payload);
}

extern "C" int AssignProcessAttr(ProcessAttr *attr, const struct ProcessPayloadHeader *header,
                                 const NumaBitmap *numaNodes, const struct PersistRemoteTarget *targets);
TEST_F(SmapConfigTest, TestAssignProcessAttr)
{
    ProcessAttr attr;
    struct ProcessPayloadHeader header = {};
    header.pid = 1025;
    header.scanType = NORMAL_SCAN;
    header.type = VM_TYPE;
    header.state = PROC_MOVE;
    header.migrateMode = MIG_RATIO_MODE;
    header.srcNid = NUMA_NO_NODE;
    header.scanTime = 200;
    header.duration = 0;
    header.nrWords = NumaWordsForCap();
    header.count = 1;
    struct PersistRemoteTarget targets[1] = {{ .nid = 4, .ratio = 50, .memSize = 0 }};
    NumaBitmap bm = {};
    ASSERT_TRUE(NumaBitmapAlloc(&bm));
    NumaBitmapSet(&bm, 0);
    NumaBitmapSet(&bm, 4);

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    memset(&attr, 0, sizeof(ProcessAttr));
    ASSERT_EQ(attr.pid, 0);
    ASSERT_EQ(attr.initLocalMemRatio, 0);
    ASSERT_EQ(attr.type, 0);
    ASSERT_EQ(attr.state, 0);
    ASSERT_EQ(attr.scanType, 0);
    ASSERT_EQ(attr.scanTime, 0);
    ASSERT_EQ(attr.isFirstScan, false);
    ASSERT_EQ(attr.enableSwap, false);
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    EXPECT_EQ(0, AssignProcessAttr(&attr, &header, &bm, targets));
    EXPECT_EQ(attr.pid, header.pid);
    EXPECT_EQ(attr.initLocalMemRatio, targets[0].ratio);
    EXPECT_EQ(attr.type, header.type);
    EXPECT_EQ(attr.state, header.state);
    EXPECT_EQ(attr.scanType, header.scanType);
    EXPECT_EQ(attr.scanTime, header.scanTime);
    EXPECT_TRUE(NumaBitmapTest(&attr.numaAttr.numaNodes, 0));
    EXPECT_TRUE(NumaBitmapTest(&attr.numaAttr.numaNodes, 4));
    EXPECT_EQ(attr.numaAttr.numaNodes.nWords, NumaWordsForCap());
    EXPECT_EQ(NUMA_NO_NODE, attr.targetConfig.sourceLocalNid);
    EXPECT_EQ(attr.isFirstScan, true);
    EXPECT_EQ(attr.enableSwap, true);
    FreeProcessAttrArrays(&attr);
    NumaBitmapFree(&bm);
}

TEST_F(SmapConfigTest, TestAssignProcessAttrRestoresIgnoreRemoteCapacity)
{
    ProcessAttr attr;
    struct ProcessPayloadHeader header = {};
    header.pid = 1025;
    header.scanType = NORMAL_SCAN;
    header.type = PROCESS_TYPE;
    header.state = PROC_IDLE;
    header.migrateMode = MIG_RATIO_MODE;
    header.nrWords = NumaWordsForCap();
    header.count = 0;
    header.ignoreRemoteCapacity = 1;
    struct PersistRemoteTarget targets[1] = {};
    NumaBitmap bm = {};
    ASSERT_TRUE(NumaBitmapAlloc(&bm));

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    memset(&attr, 0, sizeof(ProcessAttr));
    EXPECT_EQ(0, AssignProcessAttr(&attr, &header, &bm, targets));
    EXPECT_TRUE(attr.ignoreRemoteCapacity);
    NumaBitmapFree(&attr.numaAttr.numaNodes);
    NumaBitmapFree(&bm);
}

TEST_F(SmapConfigTest, TestAssignProcessAttrIgnoreRemoteCapacityDefault)
{
    ProcessAttr attr;
    struct ProcessPayloadHeader header = {};
    header.pid = 1025;
    header.scanType = NORMAL_SCAN;
    header.type = PROCESS_TYPE;
    header.state = PROC_IDLE;
    header.migrateMode = MIG_RATIO_MODE;
    header.nrWords = NumaWordsForCap();
    header.count = 0;
    header.ignoreRemoteCapacity = 0;
    struct PersistRemoteTarget targets[1] = {};
    NumaBitmap bm = {};
    ASSERT_TRUE(NumaBitmapAlloc(&bm));

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    memset(&attr, 0, sizeof(ProcessAttr));
    EXPECT_EQ(0, AssignProcessAttr(&attr, &header, &bm, targets));
    EXPECT_FALSE(attr.ignoreRemoteCapacity);
    NumaBitmapFree(&attr.numaAttr.numaNodes);
    NumaBitmapFree(&bm);
}

TEST_F(SmapConfigTest, TestAssignProcessAttrRestoresIgnoreRemoteCapacity)
{
    ProcessAttr attr;
    struct ProcessPayload payload = {0};
    payload.pid = 1025;
    payload.scanType = NORMAL_SCAN;
    payload.type = PROCESS_TYPE;
    payload.state = PROC_IDLE;
    payload.migrateMode = MIG_RATIO_MODE;
    payload.count = 0;
    payload.ignoreRemoteCapacity = 1;

    memset(&attr, 0, sizeof(ProcessAttr));
    EXPECT_EQ(0, AssignProcessAttr(&attr, &payload));
    EXPECT_TRUE(attr.ignoreRemoteCapacity);
}

TEST_F(SmapConfigTest, TestAssignProcessAttrIgnoreRemoteCapacityDefault)
{
    ProcessAttr attr;
    struct ProcessPayload payload = {0};
    payload.pid = 1025;
    payload.scanType = NORMAL_SCAN;
    payload.type = PROCESS_TYPE;
    payload.state = PROC_IDLE;
    payload.migrateMode = MIG_RATIO_MODE;
    payload.count = 0;
    payload.ignoreRemoteCapacity = 0;

    memset(&attr, 0, sizeof(ProcessAttr));
    EXPECT_EQ(0, AssignProcessAttr(&attr, &payload));
    EXPECT_FALSE(attr.ignoreRemoteCapacity);
}

extern "C" size_t CalcNumaConfigLen(void);
extern "C" bool IsProcessConfigValid(char *processBase, size_t totalLen);
TEST_F(SmapConfigTest, TestIsProcessConfigValid)
{
    size_t numaConfigLen = 10;
    MOCKER(CalcNumaConfigLen).stubs().will(returnValue(numaConfigLen));

    uint32_t nrWords = NumaWordsForCap();
    size_t stride = CONFIG_PROC_HEADER_LEN + (size_t)nrWords * sizeof(unsigned long);
    char *buf = (char *)calloc(1, PAYLOAD_HEADER_LEN + stride);
    ASSERT_NE(nullptr, buf);
    struct PayloadHeader *header = (struct PayloadHeader *)buf;
    header->len = (uint32_t)stride;
    struct ProcessPayloadHeader *ph = (struct ProcessPayloadHeader *)(buf + PAYLOAD_HEADER_LEN);
    ph->nrWords = nrWords;
    ph->count = 0;

    size_t totalLen = (size_t)header->len + PAYLOAD_HEADER_LEN + CONFIG_HEADER_LEN + numaConfigLen;
    EXPECT_TRUE(IsProcessConfigValid(buf, totalLen));

    header->len--;
    EXPECT_FALSE(IsProcessConfigValid(buf, totalLen));
    free(buf);
}

extern "C" bool HasProcessConfig(size_t totalLen);
TEST_F(SmapConfigTest, TestHasProcessConfig)
{
    bool ret;
    size_t numaConfigLen = 10;
    size_t totalLen = numaConfigLen + CONFIG_HEADER_LEN;

    MOCKER(CalcNumaConfigLen).stubs().will(returnValue(numaConfigLen));
    ret = HasProcessConfig(totalLen);
    EXPECT_FALSE(ret);

    totalLen++;
    ret = HasProcessConfig(totalLen);
    EXPECT_TRUE(ret);
}

extern "C" char *JumpToProcessPayload(char *processBase);
extern "C" int RecoverProcessConfig(char *processBase);
TEST_F(SmapConfigTest, TestRecoverProcessConfig)
{
    int ret;
    int nrProcess = 2;
    ProcessAttr *attr;
    struct ProcessManager manager; memset(&manager, 0, sizeof(manager));

    struct PersistRemoteTarget t0[1] = {{ .nid = 4, .ratio = 25, .memSize = 0 }};
    struct PersistRemoteTarget t1[1] = {{ .nid = 5, .ratio = 15, .memSize = 0 }};
    const int bits0[] = {0, 4};
    const int bits1[] = {0, 5};
    alignas(8) char buf[1024] = {};
    size_t off = BuildV3Record(buf, 1025, NORMAL_SCAN, PROCESS_TYPE, PROC_IDLE, MIG_RATIO_MODE, 200, bits0, 2,
                               t0, 1);
    off += BuildV3Record(buf + off, 1026, NORMAL_SCAN, PROCESS_TYPE, PROC_IDLE, MIG_RATIO_MODE, 200, bits1, 2,
                         t1, 1);
    struct PayloadHeader header = {.len = (uint32_t)off};

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(JumpToProcessPayload).stubs().will(returnValue(static_cast<char *>(buf)));
    MOCKER(InitProcessMigrationTargetState).expects(exactly(nrProcess));
    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(IsPidUsingHugePages).stubs().will(returnValue((int)false));
    ret = RecoverProcessConfig((char *)&header);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(nrProcess, manager.nr[PROCESS_TYPE]);
    EXPECT_EQ(1025, PmHeadAttr(&manager)->pid);
    EXPECT_EQ(1026, PmNthAttr(&manager, 1)->pid);

    attr = PmHeadAttr(&manager);
    while (attr) {
        PidSlotRemove(&manager, (attr)->pid);
        attr = PmHeadAttr(&manager);
    }
    ASSERT_EQ(nullptr, PmHeadAttr(&manager));
}

TEST_F(SmapConfigTest, TestRecoverProcessConfigTwo)
{
    int ret;
    struct ProcessManager manager; memset(&manager, 0, sizeof(manager));
    struct PersistRemoteTarget t0[1] = {{ .nid = 4, .ratio = 25, .memSize = 0 }};
    const int bits0[] = {0, 4};
    alignas(8) char buf[512] = {};
    size_t off = BuildV3Record(buf, 1025, NORMAL_SCAN, PROCESS_TYPE, PROC_IDLE, MIG_RATIO_MODE, 200, bits0, 2,
                               t0, 1);
    struct PayloadHeader header = {.len = (uint32_t)off};

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(JumpToProcessPayload).stubs().will(returnValue(static_cast<char *>(buf)));
    MOCKER(calloc).stubs().will(returnValue(static_cast<void *>(nullptr)));
    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(IsPidUsingHugePages).stubs().will(returnValue((int)false));
    ret = RecoverProcessConfig((char *)&header);
    EXPECT_EQ(-ENOMEM, ret);
    ASSERT_EQ(nullptr, PmHeadAttr(&manager));
}

TEST_F(SmapConfigTest, TestRecoverProcessConfigPidNotExist)
{
    /* 进程已退出（-ESRCH）时同样跳过恢复，不进入纳管流程 */
    int ret;
    struct ProcessManager manager; memset(&manager, 0, sizeof(manager));
    struct PersistRemoteTarget t0[1] = {{ .nid = 4, .ratio = 25, .memSize = 0 }};
    const int bits[] = {0, 4};
    alignas(8) char buf[512] = {};
    size_t off = BuildV3Record(buf, 1025, NORMAL_SCAN, PROCESS_TYPE, PROC_IDLE, MIG_RATIO_MODE, 200, bits, 2,
                               t0, 1);
    struct PayloadHeader header = {.len = (uint32_t)off};

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(JumpToProcessPayload).stubs().will(returnValue(static_cast<char *>(buf)));
    MOCKER(InitProcessMigrationTargetState).expects(never());
    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(IsPidUsingHugePages).stubs().will(returnValue(-ESRCH));
    ret = RecoverProcessConfig((char *)&header);
    EXPECT_EQ(0, ret);
    ASSERT_EQ(nullptr, PmHeadAttr(&manager));
}

TEST_F(SmapConfigTest, TestRecoverProcessConfigRestoresPairMultiRemoteTarget)
{
    struct ProcessManager manager; memset(&manager, 0, sizeof(manager));
    /* 0x53 = bits 0,1,4,6 */
    struct PersistRemoteTarget t0[2] = {{ .nid = 4, .ratio = 0, .memSize = 2048 },
                                        { .nid = 6, .ratio = 0, .memSize = 4096 }};
    const int bits[] = {0, 1, 4, 6};
    alignas(8) char buf[512] = {};
    size_t off = BuildV3Record(buf, 1234, NORMAL_SCAN, PROCESS_TYPE, PROC_IDLE, MIG_MEMSIZE_MODE, 200, bits, 4,
                               t0, 2);
    /* 记录迁出源本地 NUMA，校验恢复后 sourceLocalNid 生效 */
    reinterpret_cast<struct ProcessPayloadHeader *>(buf)->srcNid = 2;
    struct PayloadHeader header = {.len = (uint32_t)off};

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(GetPageSize).stubs().will(returnValue(static_cast<uint32_t>(PAGESIZE_4K)));
    MOCKER(JumpToProcessPayload).stubs().will(returnValue(static_cast<char *>(buf)));
    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(IsPidUsingHugePages).stubs().will(returnValue((int)false));

    EXPECT_EQ(0, RecoverProcessConfig((char *)&header));
    ASSERT_NE(nullptr, PmHeadAttr(&manager));
    EXPECT_EQ(2U, PmHeadAttr(&manager)->targetConfig.count);
    EXPECT_EQ(MIG_MEMSIZE_MODE, PmHeadAttr(&manager)->targetConfig.migrateMode);
    EXPECT_EQ(2, PmHeadAttr(&manager)->targetConfig.sourceLocalNid);
    EXPECT_TRUE(NumaBitmapTest(&PmHeadAttr(&manager)->numaAttr.numaNodes, 0));
    EXPECT_TRUE(NumaBitmapTest(&PmHeadAttr(&manager)->numaAttr.numaNodes, 1));
    EXPECT_TRUE(NumaBitmapTest(&PmHeadAttr(&manager)->numaAttr.numaNodes, 4));
    EXPECT_TRUE(NumaBitmapTest(&PmHeadAttr(&manager)->numaAttr.numaNodes, 6));
    EXPECT_EQ(4, PmHeadAttr(&manager)->targetConfig.targets[0].remoteNid);
    EXPECT_EQ(2048U, PmHeadAttr(&manager)->targetConfig.targets[0].memSizeKB);
    EXPECT_EQ(6, PmHeadAttr(&manager)->targetConfig.targets[1].remoteNid);
    EXPECT_EQ(4096U, PmHeadAttr(&manager)->targetConfig.targets[1].memSizeKB);
    EXPECT_EQ(4, PmHeadAttr(&manager)->migrateParam[0].nid);
    EXPECT_EQ(6, PmHeadAttr(&manager)->migrateParam[1].nid);

    ProcessAttr *attr = PmHeadAttr(&manager);
    PidSlotRemove(&manager, (attr)->pid);
}

extern "C" int WriteProcessConfig(char *processBase, const struct ProcessPayload *p, int nrPayload);
TEST_F(SmapConfigTest, TestWriteProcessConfig)
{
    int ret;
    int nrProcess = 2;
    struct PayloadHeader header = {};
    struct ProcessPayload np[2] = {};
    ASSERT_TRUE(NumaBitmapAlloc(&np[0].numaNodes));
    ASSERT_TRUE(NumaBitmapAlloc(&np[1].numaNodes));
    np[0].pid = 1025;
    np[0].scanType = 25;
    np[0].type = NORMAL_SCAN;
    np[0].state = VM_TYPE;
    np[0].migrateMode = 1;
    NumaBitmapSet(&np[0].numaNodes, 0);
    NumaBitmapSet(&np[0].numaNodes, 2);
    np[0].scanTime = 200;
    np[1].pid = 1026;
    np[1].scanType = 15;
    np[1].type = NORMAL_SCAN;
    np[1].state = VM_TYPE;
    np[1].migrateMode = 2;
    NumaBitmapSet(&np[1].numaNodes, 1);
    NumaBitmapSet(&np[1].numaNodes, 2);
    np[1].scanTime = 200;

    uint32_t nrWords = NumaWordsForCap();
    size_t stride = CONFIG_PROC_HEADER_LEN + (size_t)nrWords * sizeof(unsigned long);
    char *payload = (char *)calloc(nrProcess, stride);
    ASSERT_NE(nullptr, payload);

    MOCKER(JumpToProcessPayload).stubs().will(returnValue(payload));
    ret = WriteProcessConfig((char *)&header, np, nrProcess);
    EXPECT_EQ(0, ret);
    EXPECT_EQ((uint32_t)(nrProcess * stride), header.len);

    struct ProcessPayloadHeader *h0 = (struct ProcessPayloadHeader *)payload;
    EXPECT_EQ(np[0].pid, h0->pid);
    EXPECT_EQ(nrWords, h0->nrWords);
    unsigned long *w0 = (unsigned long *)(payload + CONFIG_PROC_HEADER_LEN);
    EXPECT_TRUE((w0[0] & NID_MASK(0)) != 0);
    EXPECT_TRUE((w0[0] & NID_MASK(2)) != 0);
    struct ProcessPayloadHeader *h1 = (struct ProcessPayloadHeader *)(payload + stride);
    EXPECT_EQ(np[1].pid, h1->pid);
    EXPECT_EQ(nrWords, h1->nrWords);
    unsigned long *w1 = (unsigned long *)(payload + stride + CONFIG_PROC_HEADER_LEN);
    EXPECT_TRUE((w1[0] & NID_MASK(1)) != 0);
    EXPECT_TRUE((w1[0] & NID_MASK(2)) != 0);

    free(payload);
    NumaBitmapFree(&np[0].numaNodes);
    NumaBitmapFree(&np[1].numaNodes);
}

extern "C" int BuildAllProcessPayload(struct ProcessPayload **payload, int *len);
TEST_F(SmapConfigTest, TestBuildAllProcessPayload)
{
    int ret;
    int nrProcess = 2;
    int len;
    struct ProcessManager manager;
    memset(&manager, 0, sizeof(manager));
    manager.nr[0] = 0;
    manager.nr[1] = 2;
    ProcessAttr *attr;
    ProcessAttr *attr1 = nullptr;
    ProcessAttr *attr2 = nullptr;
    struct ProcessPayload *payload = nullptr;

    attr1 = (ProcessAttr *)malloc(sizeof(*attr1));
    attr2 = (ProcessAttr *)malloc(sizeof(*attr2));

    ASSERT_NE(nullptr, attr1);
    ASSERT_NE(nullptr, attr2);
    memset(attr1, 0, sizeof(*attr1));
    memset(attr2, 0, sizeof(*attr2));

    attr1->type = VM_TYPE;
    attr1->pid = 1025;
    attr1->initLocalMemRatio = 25;
    attr1->state = PROC_IDLE;
    attr1->scanTime = 200;
    attr1->scanType = NORMAL_SCAN;
    attr1->targetConfig.sourceLocalNid = NUMA_NO_NODE;
    ASSERT_TRUE(NumaBitmapAlloc(&attr1->numaAttr.numaNodes));
    /* 0x22 = bits 1,5 */
    NumaBitmapSet(&attr1->numaAttr.numaNodes, 1);
    NumaBitmapSet(&attr1->numaAttr.numaNodes, 5);
    attr2->type = VM_TYPE;
    attr2->pid = 1026;
    attr2->initLocalMemRatio = 15;
    attr2->state = PROC_IDLE;
    attr2->scanTime = 200;
    attr2->scanType = NORMAL_SCAN;
    attr2->targetConfig.sourceLocalNid = NUMA_NO_NODE;
    ASSERT_TRUE(NumaBitmapAlloc(&attr2->numaAttr.numaNodes));
    /* 0x44 = bits 2,6 */
    NumaBitmapSet(&attr2->numaAttr.numaNodes, 2);
    NumaBitmapSet(&attr2->numaAttr.numaNodes, 6);

    PidSlotAdd(&manager, attr1);
    PidSlotAdd(&manager, attr2);

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    ret = BuildAllProcessPayload(&payload, &len);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(2, len);
    EXPECT_NE(nullptr, payload);
    EXPECT_EQ(attr1->pid, payload[0].pid);
    EXPECT_EQ(attr2->pid, payload[1].pid);
    EXPECT_TRUE(NumaBitmapTest(&payload[0].numaNodes, 1));
    EXPECT_TRUE(NumaBitmapTest(&payload[0].numaNodes, 5));
    EXPECT_TRUE(NumaBitmapTest(&payload[1].numaNodes, 2));
    EXPECT_TRUE(NumaBitmapTest(&payload[1].numaNodes, 6));

    attr = PmHeadAttr(&manager);
    while (attr) {
        PidSlotRemove(&manager, (attr)->pid);
        attr = PmHeadAttr(&manager);
    }
    ASSERT_EQ(nullptr, PmHeadAttr(&manager));
    for (int i = 0; i < len; i++) {
        NumaBitmapFree(&payload[i].numaNodes);
    }
    free(payload);
}

TEST_F(SmapConfigTest, TestBuildAllProcessPayloadTwo)
{
    int ret;
    int len;
    struct ProcessManager manager;
    memset(&manager, 0, sizeof(manager));
    manager.nr[0] = 0;
    manager.nr[1] = 2;
    ProcessAttr *attr;
    ProcessAttr *attr1 = nullptr;
    ProcessAttr *attr2 = nullptr;
    struct ProcessPayload *payload = nullptr;

    attr1 = (ProcessAttr *)malloc(sizeof(*attr1));
    attr2 = (ProcessAttr *)malloc(sizeof(*attr2));

    ASSERT_NE(nullptr, attr1);
    ASSERT_NE(nullptr, attr2);
    memset(attr1, 0, sizeof(*attr1));
    memset(attr2, 0, sizeof(*attr2));

    attr1->type = PROCESS_TYPE;
    attr1->pid = 1234;
    attr1->initLocalMemRatio = 50;
    attr1->state = PROC_IDLE;
    attr1->scanTime = 2000;
    attr1->scanType = NORMAL_SCAN;
    attr1->targetConfig.sourceLocalNid = NUMA_NO_NODE;
    ASSERT_TRUE(NumaBitmapAlloc(&attr1->numaAttr.numaNodes));
    /* 0x22 = bits 1,5 */
    NumaBitmapSet(&attr1->numaAttr.numaNodes, 1);
    NumaBitmapSet(&attr1->numaAttr.numaNodes, 5);
    attr2->type = VM_TYPE;
    attr2->pid = 1235;
    attr2->initLocalMemRatio = 40;
    attr2->state = PROC_IDLE;
    attr2->scanTime = 3000;
    attr2->scanType = HAM_SCAN;
    attr2->targetConfig.sourceLocalNid = NUMA_NO_NODE;
    ASSERT_TRUE(NumaBitmapAlloc(&attr2->numaAttr.numaNodes));
    /* 0x44 = bits 2,6 */
    NumaBitmapSet(&attr2->numaAttr.numaNodes, 2);
    NumaBitmapSet(&attr2->numaAttr.numaNodes, 6);

    PidSlotAdd(&manager, attr1);
    PidSlotAdd(&manager, attr2);

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    ret = BuildAllProcessPayload(&payload, &len);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(2, len);
    EXPECT_NE(nullptr, payload);
    EXPECT_EQ(attr1->pid, payload[0].pid);
    EXPECT_EQ(attr2->pid, payload[1].pid);
    EXPECT_TRUE(NumaBitmapTest(&payload[0].numaNodes, 1));
    EXPECT_TRUE(NumaBitmapTest(&payload[0].numaNodes, 5));
    EXPECT_TRUE(NumaBitmapTest(&payload[1].numaNodes, 2));
    EXPECT_TRUE(NumaBitmapTest(&payload[1].numaNodes, 6));

    attr = PmHeadAttr(&manager);
    while (attr) {
        PidSlotRemove(&manager, (attr)->pid);
        attr = PmHeadAttr(&manager);
    }
    ASSERT_EQ(nullptr, PmHeadAttr(&manager));
    for (int i = 0; i < len; i++) {
        NumaBitmapFree(&payload[i].numaNodes);
    }
    free(payload);
}

TEST_F(SmapConfigTest, TestBuildAllProcessPayloadPersistsPendingPairTargetAsEffectiveTarget)
{
    struct ProcessManager manager;
    memset(&manager, 0, sizeof(manager));
    ProcessAttr attr = {};
    struct ProcessPayload *payload = nullptr;
    int len = 0;
    attr.type = PROCESS_TYPE;
    attr.pid = 1234;
    attr.scanType = NORMAL_SCAN;
    attr.state = PROC_MIGRATE;
    ASSERT_TRUE(NumaBitmapAlloc(&attr.numaAttr.numaNodes));
    /* 0x53 = bits 0,1,4,6 */
    NumaBitmapSet(&attr.numaAttr.numaNodes, 0);
    NumaBitmapSet(&attr.numaAttr.numaNodes, 1);
    NumaBitmapSet(&attr.numaAttr.numaNodes, 4);
    NumaBitmapSet(&attr.numaAttr.numaNodes, 6);
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = 0;
    attr.targetConfig.count = 2;
    attr.targetConfig.targets[0] = {4, 0, 2048};
    attr.targetConfig.targets[1] = {6, 0, 4096};
    attr.pendingTargetConfigValid = true;
    attr.pendingTargetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.pendingTargetConfig.sourceLocalNid = 2;
    attr.pendingTargetConfig.count = 1;
    attr.pendingTargetConfig.targets[0] = {8, 0, 8192};
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &attr);

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(GetPageSize).stubs().will(returnValue(static_cast<uint32_t>(PAGESIZE_4K)));

    EXPECT_EQ(0, BuildAllProcessPayload(&payload, &len));
    ASSERT_NE(nullptr, payload);
    EXPECT_EQ(1, len);
    EXPECT_EQ(PROC_IDLE, payload[0].state);
    /* numaAttr.numaNodes is user-synthesized; persisted value is the last read-back result. */
    EXPECT_EQ(0x53UL, payload[0].numaNodes.bits[0]);
    EXPECT_EQ(MIG_MEMSIZE_MODE, payload[0].migrateMode);
    EXPECT_EQ(2, payload[0].srcNid);
    EXPECT_EQ(1, payload[0].count);
    EXPECT_EQ(8, payload[0].migrateParam[0].nid);
    EXPECT_EQ(8192U, payload[0].migrateParam[0].memSize);
    NumaBitmapFree(&payload[0].numaNodes);
    free(payload);
    NumaBitmapFree(&attr.numaAttr.numaNodes);
}

TEST_F(SmapConfigTest, TestBuildAllProcessPayloadPersistsIgnoreRemoteCapacity)
{
    struct ProcessManager manager;
    memset(&manager, 0, sizeof(manager));
    ProcessAttr attr = {};
    struct ProcessPayload *payload = nullptr;
    int len = 0;
    attr.type = PROCESS_TYPE;
    attr.pid = 1234;
    attr.scanType = NORMAL_SCAN;
    attr.state = PROC_IDLE;
    attr.migrateMode = MIG_RATIO_MODE;
    attr.ignoreRemoteCapacity = true;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &attr);

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));

    EXPECT_EQ(0, BuildAllProcessPayload(&payload, &len));
    ASSERT_NE(nullptr, payload);
    EXPECT_EQ(1, len);
    EXPECT_EQ(1, payload[0].ignoreRemoteCapacity);
    free(payload);
}

TEST_F(SmapConfigTest, TestBuildAllProcessPayloadPersistsPendingIgnoreRemoteCapacity)
{
    struct ProcessManager manager;
    memset(&manager, 0, sizeof(manager));
    ProcessAttr attr = {};
    struct ProcessPayload *payload = nullptr;
    int len = 0;
    attr.type = PROCESS_TYPE;
    attr.pid = 1234;
    attr.scanType = NORMAL_SCAN;
    attr.state = PROC_MIGRATE;
    attr.migrateMode = MIG_RATIO_MODE;
    attr.ignoreRemoteCapacity = false;
    attr.pendingTargetConfigValid = true;
    attr.pendingIgnoreRemoteCapacity = true;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &attr);

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));

    EXPECT_EQ(0, BuildAllProcessPayload(&payload, &len));
    ASSERT_NE(nullptr, payload);
    EXPECT_EQ(1, len);
    EXPECT_EQ(PROC_IDLE, payload[0].state);
    EXPECT_EQ(1, payload[0].ignoreRemoteCapacity);
    free(payload);
}

TEST_F(SmapConfigTest, TestBuildAllProcessPayloadPersistsIgnoreRemoteCapacity)
{
    struct ProcessManager manager; memset(&manager, 0, sizeof(manager));
    ProcessAttr attr = {};
    struct ProcessPayload *payload = nullptr;
    int len = 0;
    attr.type = PROCESS_TYPE;
    attr.pid = 1234;
    attr.scanType = NORMAL_SCAN;
    attr.state = PROC_IDLE;
    attr.migrateMode = MIG_RATIO_MODE;
    attr.ignoreRemoteCapacity = true;
    memset(&manager.slots, 0, sizeof(manager.slots)); PidSlotAdd(&manager, &attr);

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));

    EXPECT_EQ(0, BuildAllProcessPayload(&payload, &len));
    ASSERT_NE(nullptr, payload);
    EXPECT_EQ(1, len);
    EXPECT_EQ(1, payload[0].ignoreRemoteCapacity);
    free(payload);
}

TEST_F(SmapConfigTest, TestBuildAllProcessPayloadPersistsPendingIgnoreRemoteCapacity)
{
    struct ProcessManager manager; memset(&manager, 0, sizeof(manager));
    ProcessAttr attr = {};
    struct ProcessPayload *payload = nullptr;
    int len = 0;
    attr.type = PROCESS_TYPE;
    attr.pid = 1234;
    attr.scanType = NORMAL_SCAN;
    attr.state = PROC_MIGRATE;
    attr.migrateMode = MIG_RATIO_MODE;
    attr.ignoreRemoteCapacity = false;
    attr.pendingTargetConfigValid = true;
    attr.pendingIgnoreRemoteCapacity = true;
    memset(&manager.slots, 0, sizeof(manager.slots)); PidSlotAdd(&manager, &attr);

    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));

    EXPECT_EQ(0, BuildAllProcessPayload(&payload, &len));
    ASSERT_NE(nullptr, payload);
    EXPECT_EQ(1, len);
    EXPECT_EQ(PROC_IDLE, payload[0].state);
    EXPECT_EQ(1, payload[0].ignoreRemoteCapacity);
    free(payload);
}

extern "C" int MapAndWriteProcessConfig(int fd, size_t mapLen, struct ProcessPayload *payload, int nrPayload);
TEST_F(SmapConfigTest, TestMapAndWriteProcessConfig)
{
    int ret;
    int fd;
    int nrPayload = 1;
    char addr;
    char processBase;
    size_t mapLen;
    struct ProcessPayload payload = {};

    MOCKER(MapConfig).stubs().will(returnValue(static_cast<char *>(nullptr)));
    ret = MapAndWriteProcessConfig(fd, mapLen, &payload, nrPayload);
    EXPECT_EQ(-EBADF, ret);

    GlobalMockObject::verify();
    MOCKER(MapConfig).stubs().will(returnValue(&addr));
    MOCKER(JumpToProcessConfig).stubs().will(returnValue(&processBase));
    MOCKER(WriteProcessConfig).stubs().will(returnValue(-EINVAL));
    ret = MapAndWriteProcessConfig(fd, mapLen, &payload, nrPayload);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    MOCKER(MapConfig).stubs().will(returnValue(&addr));
    MOCKER(JumpToProcessConfig).stubs().will(returnValue(&processBase));
    MOCKER(WriteProcessConfig).stubs().will(returnValue(0));
    MOCKER(WriteHeader).stubs().will(ignoreReturnValue());
    MOCKER(UnmapConfig).stubs().will(ignoreReturnValue());
    ret = MapAndWriteProcessConfig(fd, mapLen, &payload, nrPayload);
    EXPECT_EQ(0, ret);
}

TEST_F(SmapConfigTest, TestMapAndWriteProcessConfigZeroPayload)
{
    int ret;
    int fd;
    int nrPayload = 0;
    char addr;
    char processBase;
    size_t mapLen;
    struct ProcessPayload payload = {};

    MOCKER(MapConfig).stubs().will(returnValue(&addr));
    MOCKER(JumpToProcessConfig).stubs().will(returnValue(&processBase));
    MOCKER(WriteProcessConfig).stubs().will(returnValue(0));
    MOCKER(WriteHeader).stubs().will(ignoreReturnValue());
    MOCKER(UnmapConfig).stubs().will(ignoreReturnValue());
    ret = MapAndWriteProcessConfig(fd, mapLen, &payload, nrPayload);
    EXPECT_EQ(0, ret);
}

extern "C" int ChangeProcessConfig(int fd);
TEST_F(SmapConfigTest, TestChangeProcessConfigExtendFile)
{
    int ret;
    int fd;
    size_t oldLen = 30;
    size_t newLen = 48;
    struct SmapConfigHeader header = {.ver = SMAP_CONFIG_VER, .headerLen = CONFIG_HEADER_LEN, .totalLen = oldLen};

    MOCKER(ParseHeader).stubs().with(any(), outBoundP(&header, sizeof(header))).will(returnValue(0));
    MOCKER(BuildAllProcessPayload).stubs().will(returnValue(0));
    MOCKER(CalcConfigLen).stubs().will(returnValue(newLen));
    MOCKER(TruncateConfig).stubs().will(returnValue(0));
    MOCKER(MapAndWriteProcessConfig).stubs().will(returnValue(-ENOENT));
    ret = ChangeProcessConfig(fd);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestChangeProcessConfigShrinkFile)
{
    int ret;
    int fd;
    size_t oldLen = 30;
    size_t newLen = 20;
    struct SmapConfigHeader header = {.ver = SMAP_CONFIG_VER, .headerLen = CONFIG_HEADER_LEN, .totalLen = oldLen};

    MOCKER(ParseHeader).stubs().with(any(), outBoundP(&header, sizeof(header))).will(returnValue(0));
    MOCKER(BuildAllProcessPayload).stubs().will(returnValue(0));
    MOCKER(CalcConfigLen).stubs().will(returnValue(newLen));
    MOCKER(TruncateConfig).stubs().will(returnValue(-EPERM));
    MOCKER(MapAndWriteProcessConfig).stubs().will(returnValue(0));
    ret = ChangeProcessConfig(fd);
    EXPECT_EQ(0, ret);
}

TEST_F(SmapConfigTest, TestChangeProcessConfig)
{
    int fd;
    MOCKER(ParseHeader).stubs().will(returnValue(-EBADF));
    int ret = ChangeProcessConfig(fd);
    EXPECT_EQ(-EBADF, ret);

    GlobalMockObject::verify();
    MOCKER(ParseHeader).stubs().will(returnValue(0));
    MOCKER(BuildAllProcessPayload).stubs().will(returnValue(-EINVAL));
    ret = ChangeProcessConfig(fd);
    EXPECT_EQ(-EINVAL, ret);
}

extern "C" char *JumpToNumaConfig(char *base);
extern "C" int ParseConfig(int fd, struct SmapConfigHeader *header);
TEST_F(SmapConfigTest, TestParseConfigOne)
{
    int ret;
    int fd;
    char base;
    char numaBase;
    struct SmapConfigHeader header = {.ver = SMAP_CONFIG_VER_V1};

    MOCKER(MapConfig).stubs().will(returnValue(static_cast<char *>(nullptr)));
    ret = ParseConfig(fd, &header);
    EXPECT_EQ(-EBADF, ret);

    GlobalMockObject::verify();
    MOCKER(MapConfig).stubs().will(returnValue(reinterpret_cast<char *>(&base)));
    MOCKER(IsRunModeValid).stubs().will(returnValue(true));
    MOCKER(RecoverRunMode).stubs().will(ignoreReturnValue());
    MOCKER(JumpToNumaConfig).stubs().will(returnValue(reinterpret_cast<char *>(&numaBase)));
    MOCKER(IsNumaConfigValid).stubs().will(returnValue(true));
    MOCKER(RecoverNumaConfig).stubs().will(returnValue(-ENOENT));
    MOCKER(UnmapConfig).expects(once());
    ret = ParseConfig(fd, &header);
    EXPECT_EQ(-ENOENT, ret);
}

extern "C" char *JumpToProcessConfig(char *base);
TEST_F(SmapConfigTest, TestParseConfigTwo)
{
    int ret;
    int fd;
    char base;
    char numaBase;
    char processBase;
    struct SmapConfigHeader header = {.ver = SMAP_CONFIG_VER_V1};

    MOCKER(MapConfig).stubs().will(returnValue(reinterpret_cast<char *>(&base)));
    MOCKER(IsRunModeValid).stubs().will(returnValue(true));
    MOCKER(RecoverRunMode).stubs().will(ignoreReturnValue());
    MOCKER(JumpToNumaConfig).stubs().will(returnValue(reinterpret_cast<char *>(&numaBase)));
    MOCKER(IsNumaConfigValid).stubs().will(returnValue(true));
    MOCKER(RecoverNumaConfig).stubs().will(returnValue(0));
    MOCKER(HasProcessConfig).stubs().will(returnValue(false));
    MOCKER(RecoverProcessConfig).expects(never());
    MOCKER(UnmapConfig).expects(once());
    ret = ParseConfig(fd, &header);
    EXPECT_EQ(0, ret);

    GlobalMockObject::verify();
    MOCKER(MapConfig).stubs().will(returnValue(reinterpret_cast<char *>(&base)));
    MOCKER(IsRunModeValid).stubs().will(returnValue(true));
    MOCKER(RecoverRunMode).stubs().will(ignoreReturnValue());
    MOCKER(JumpToNumaConfig).stubs().will(returnValue(reinterpret_cast<char *>(&numaBase)));
    MOCKER(IsNumaConfigValid).stubs().will(returnValue(true));
    MOCKER(RecoverNumaConfig).stubs().will(returnValue(0));
    MOCKER(HasProcessConfig).stubs().will(returnValue(true));
    MOCKER(JumpToProcessConfig).stubs().will(returnValue(reinterpret_cast<char *>(&processBase)));
    MOCKER(IsProcessConfigValid).stubs().will(returnValue(true));
    MOCKER(HasProcessConfig).stubs().will(returnValue(true));
    MOCKER(RecoverProcessConfig).stubs().will(returnValue(-EPERM));
    MOCKER(UnmapConfig).expects(once());
    ret = ParseConfig(fd, &header);
    EXPECT_EQ(-EPERM, ret);
}

TEST_F(SmapConfigTest, TestParseConfigThree)
{
    int ret;
    int fd;
    char base;
    char numaBase;
    struct SmapConfigHeader header = {.ver = SMAP_CONFIG_VER_V1};
    MOCKER(MapConfig).stubs().will(returnValue(reinterpret_cast<char *>(&base)));
    MOCKER(IsRunModeValid).stubs().will(returnValue(false));
    ret = ParseConfig(fd, &header);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    MOCKER(MapConfig).stubs().will(returnValue(reinterpret_cast<char *>(&base)));
    MOCKER(IsRunModeValid).stubs().will(returnValue(true));
    MOCKER(RecoverRunMode).stubs().will(ignoreReturnValue());
    MOCKER(JumpToNumaConfig).stubs().will(returnValue(reinterpret_cast<char *>(&numaBase)));
    MOCKER(IsNumaConfigValid).stubs().will(returnValue(false));
    ret = ParseConfig(fd, &header);
    EXPECT_EQ(-EINVAL, ret);
}

extern "C" int ReadConfig(int fd);
TEST_F(SmapConfigTest, TestReadConfig)
{
    int ret;
    int fd;

    MOCKER(ParseHeader).stubs().will(returnValue(-ENOENT));
    MOCKER(ParseConfig).expects(never());
    ret = ReadConfig(fd);
    EXPECT_EQ(-ENOENT, ret);

    GlobalMockObject::verify();
    MOCKER(ParseHeader).stubs().will(returnValue(0));
    MOCKER(ParseConfig).stubs().will(returnValue(-EPERM));
    ret = ReadConfig(fd);
    EXPECT_EQ(-EPERM, ret);
}

extern "C" int ChangeRunMode(int fd, RunMode runMode);
TEST_F(SmapConfigTest, TestChangeRunMode)
{
    int ret;
    int fd;
    char addr;
    RunMode runMode;

    MOCKER(MapConfig).stubs().will(returnValue(static_cast<char *>(nullptr)));
    ret = ChangeRunMode(fd, runMode);
    EXPECT_EQ(-EBADF, ret);

    GlobalMockObject::verify();
    MOCKER(MapConfig).stubs().will(returnValue(&addr));
    MOCKER(WriteRunMode).stubs().will(ignoreReturnValue());
    MOCKER(UnmapConfig).stubs().will(ignoreReturnValue());
    ret = ChangeRunMode(fd, runMode);
    EXPECT_EQ(0, ret);
}

extern "C" int ChangeOneNumaConfig(int fd, struct NumaPayload *payload);
TEST_F(SmapConfigTest, TestChangeOneNumaConfig)
{
    int ret;
    int fd;
    struct NumaPayload payload;

    MOCKER(ParseHeader).stubs().will(returnValue(-ENOENT));
    MOCKER(MapConfig).expects(never());
    ret = ChangeOneNumaConfig(fd, &payload);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestChangeOneNumaConfigTwo)
{
    int ret;
    int fd;
    struct NumaPayload payload;

    MOCKER(ParseHeader).stubs().will(returnValue(0));
    MOCKER(MapConfig).stubs().will(returnValue(static_cast<char *>(nullptr)));
    ret = ChangeOneNumaConfig(fd, &payload);
    EXPECT_EQ(-EBADF, ret);

    char *addr = (char *)malloc(sizeof(char));
    char *numaBase = (char *)malloc(sizeof(char));
    GlobalMockObject::verify();
    MOCKER(ParseHeader).stubs().will(returnValue(0));
    MOCKER(MapConfig).stubs().will(returnValue(addr));
    MOCKER(JumpToNumaConfig).stubs().will(returnValue(numaBase));
    MOCKER(IsNumaConfigValid).stubs().will(returnValue(false));
    ret = ChangeOneNumaConfig(fd, &payload);
    EXPECT_EQ(-EINVAL, ret);
    free(addr);
    free(numaBase);
}

TEST_F(SmapConfigTest, TestChangeOneNumaConfigThree)
{
    int ret;
    int fd;
    struct NumaPayload payload;

    char *addr = (char *)malloc(sizeof(char));
    char *numaBase = (char *)malloc(sizeof(char));
    MOCKER(ParseHeader).stubs().will(returnValue(0));
    MOCKER(MapConfig).stubs().will(returnValue(addr));
    MOCKER(JumpToNumaConfig).stubs().will(returnValue(numaBase));
    MOCKER(IsNumaConfigValid).stubs().will(returnValue(true));
    MOCKER(WriteOneNumaConfig).stubs().will(ignoreReturnValue());
    MOCKER(UnmapConfig).stubs().will(ignoreReturnValue());
    ret = ChangeOneNumaConfig(fd, &payload);
    EXPECT_EQ(0, ret);
    free(addr);
    free(numaBase);
}

extern "C" bool DoesConfigExist(void);
extern "C" int RemoveAndOpenConfig(bool remove);
TEST_F(SmapConfigTest, TestRecoverFromConfig)
{
    int ret;
    int fd = 1;

    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd));
    MOCKER(ReadConfig).expects(never());
    MOCKER(InitSmapConfig).stubs().will(returnValue(-ENOENT));
    MOCKER(close).expects(once()).will(returnValue(0));
    ret = RecoverFromConfig();
    EXPECT_EQ(-ENOENT, ret);

    GlobalMockObject::verify();
    MOCKER(DoesConfigExist).stubs().will(returnValue(true));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd));
    MOCKER(ReadConfig).stubs().will(returnValue(0));
    MOCKER(close).expects(once()).will(returnValue(0));
    ret = RecoverFromConfig();
    EXPECT_EQ(0, ret);
}

TEST_F(SmapConfigTest, TestRecoverFromConfigTwo)
{
    int ret;
    int fd = 1;
    MOCKER(DoesConfigExist).stubs().will(returnValue(true));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(-1));
    ret = RecoverFromConfig();
    EXPECT_EQ(-1, ret);

    GlobalMockObject::verify();
    MOCKER(DoesConfigExist).stubs().will(returnValue(true));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd)).then(returnValue(-ENOENT));
    MOCKER(ReadConfig).stubs().will(returnValue(1));
    MOCKER(close).expects(once()).will(returnValue(0));
    ret = RecoverFromConfig();
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestSyncRunModeInvalidRunMode)
{
    int ret;
    int fd = 1;
    int runMode = -1;

    ret = SyncRunMode((RunMode)runMode);
    EXPECT_EQ(-EINVAL, ret);

    runMode = MAX_RUN_MODE;
    ret = SyncRunMode((RunMode)runMode);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(SmapConfigTest, TestSyncRunMode)
{
    int ret;
    int fd = 1;
    RunMode runMode = MEM_POOL_MODE;

    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd));
    MOCKER(InitSmapConfig).stubs().will(returnValue(0));
    MOCKER(ChangeRunMode).stubs().will(returnValue(-ENOENT));
    MOCKER(close).expects(once()).will(returnValue(0));
    ret = SyncRunMode(runMode);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestSyncRunModeTwo)
{
    int ret;
    RunMode runMode = MEM_POOL_MODE;

    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(-ENOENT));
    ret = SyncRunMode(runMode);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestSyncRunModeThree)
{
    int ret;
    int fd = 1;
    RunMode runMode = MEM_POOL_MODE;

    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd));
    MOCKER(InitSmapConfig).stubs().will(returnValue(-ENOENT));
    MOCKER(close).stubs().will(returnValue(0));
    ret = SyncRunMode(runMode);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestSyncOneNumaConfigInvalidLocal)
{
    int ret;
    int nrLocal = 2;
    int local = nrLocal;
    int remote = 6;
    size_t size = 256;

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    ret = SyncOneNumaConfig(local, remote, size);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(SmapConfigTest, TestSyncOneNumaConfigInvalidRemote)
{
    int ret;
    int nrLocal = 2;
    int local = 1;
    int remote = 1;
    size_t size = 256;

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    ret = SyncOneNumaConfig(local, remote, size);
    EXPECT_EQ(-EINVAL, ret);

    remote = SMAP_MAX_NUMNODES;
    ret = SyncOneNumaConfig(local, remote, size);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(SmapConfigTest, TestSyncOneNumaConfig)
{
    int ret;
    int fd = 1;
    int nrLocal = 2;
    int local = 1;
    int remote = 6;
    size_t size = 256;

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd));
    MOCKER(InitSmapConfig).stubs().will(returnValue(0));
    MOCKER(ChangeOneNumaConfig).stubs().will(returnValue(-ENOENT));
    MOCKER(close).expects(once()).will(returnValue(0));
    ret = SyncOneNumaConfig(local, remote, size);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestSyncOneNumaConfigTwo)
{
    int ret;
    int nrLocal = 2;
    int local = 1;
    int remote = 6;
    size_t size = 256;

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(-ENOENT));
    ret = SyncOneNumaConfig(local, remote, size);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestSyncOneNumaConfigSuccess)
{
    int ret;
    int fd = 1;
    int nrLocal = 2;
    int local = 1;
    int remote = 6;
    size_t size = 256;

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    MOCKER(DoesConfigExist).stubs().will(returnValue(true));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd));
    MOCKER(ChangeOneNumaConfig).stubs().will(returnValue(0));
    MOCKER(close).expects(once()).will(returnValue(0));
    ret = SyncOneNumaConfig(local, remote, size);
    EXPECT_EQ(0, ret);
}

TEST_F(SmapConfigTest, TestSyncOneNumaConfigThree)
{
    int ret;
    int nrLocal = 2;
    int local = 1;
    int remote = 6;
    size_t size = 256;

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocal));
    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(0));
    MOCKER(InitSmapConfig).stubs().will(returnValue(-ENOENT));
    MOCKER(close).stubs().will(returnValue(0));
    ret = SyncOneNumaConfig(local, remote, size);
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestSyncAllProcessConfig)
{
    int ret;
    int fd = 1;

    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd));
    MOCKER(InitSmapConfig).stubs().will(returnValue(0));
    MOCKER(ChangeProcessConfig).stubs().will(returnValue(-ENOENT));
    MOCKER(close).expects(once()).will(returnValue(0));
    ret = SyncAllProcessConfig();
    EXPECT_EQ(-ENOENT, ret);
}

TEST_F(SmapConfigTest, TestSyncAllProcessConfigTwo)
{
    int ret;
    int fd = 1;

    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(-ENOENT));
    ret = SyncAllProcessConfig();
    EXPECT_EQ(-ENOENT, ret);

    GlobalMockObject::verify();
    MOCKER(DoesConfigExist).stubs().will(returnValue(false));
    MOCKER(RemoveAndOpenConfig).stubs().will(returnValue(fd));
    MOCKER(InitSmapConfig).stubs().will(returnValue(-EBADF));
    MOCKER(close).stubs().will(returnValue(0));
    ret = SyncAllProcessConfig();
    EXPECT_EQ(-EBADF, ret);
}
