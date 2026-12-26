/*
 * Description: smap5.0 user manage ut code
 * Create: 2024-09-18
 */

#include <sys/wait.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "gtest/gtest.h"
#include "mockcpp/mokc.h"

#include "manage/access_ioctl.h"
#include "manage/manage.h"
#include "manage/node_matrix.h"
#include "manage/manage_internal.h"
#include "manage/smap_config.h"
#include "manage/thread.h"
#include "securec.h"
#include "strategy/strategy_config.h"

static inline NumaBitmap BmFromWord(unsigned long w)
{
    NumaBitmap bm = {};
    (void)NumaBitmapAlloc(&bm);
    if (bm.bits != NULL) {
        bm.bits[0] = w;
    }
    return bm;
}

using namespace std;

// Test-only compat: old compile-time NUMA constants (8 local + 18 remote)
#define OLD_REMOTE_NUMA_NUM 18
#define OLD_REMOTE_NUMA_BITS 18
#define OLD_LOCAL_NUMA_NUM 8
#define OLD_LOCAL_NUMA_BITS 8
#define OLD_MAX_NODES (OLD_LOCAL_NUMA_NUM + OLD_REMOTE_NUMA_NUM)

#define BIT(i) (1U << (i))

extern "C" void FreeProceccesAttr(ProcessAttr *attr);
static cpu_set_t g_fake_cpu_mask;
extern "C" struct ProcessManager g_processManager;
extern "C" int BuildPidPairPlans(struct ProcessManager *manager, ProcessAttr *process, uint32_t **plannedOut,
                                 int *plannedNrLocalOut);
extern "C" void CalRemoteMemUsed(void);
extern "C" uint32_t g_pageSizeNormal;
extern "C" uint32_t g_pageSizeHuge;
extern "C" RunMode g_runMode;
extern "C" void RemoteNumaInfoInit();
extern "C" int GetNodeFromCpu(int cpu);
extern "C" int RefreshManagedLocalState(ProcessAttr *attr, bool fullReplacement);
extern "C" int RefreshManagedLocalStatePeriodic(ProcessAttr *attr);
extern "C" int UpdateManagedProcessTrackingMode(ProcessAttr *attr, ScanType scanType, uint32_t scanTime,
                                                uint32_t duration);
extern "C" int SetLocalNumaByCpu(pid_t pid, uint32_t *nodeBitmap);
extern "C" int GetProcessNumaMapsObservation(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                             uint64_t numaPages[SMAP_MAX_NUMNODES]);
extern "C" int PrepareProcessManageCandidate(ProcessParam *param, PidType type, ProcessManageCandidate *candidate);
extern "C" int StagePendingMigrationTargets(ProcessAttr *attr, const ProcessTargetConfig *config,
                                            bool ignoreRemoteCapacity);
extern "C" void DiscardProcessManageCandidate(ProcessManageCandidate *candidate);
extern "C" void PublishProcessManageCandidate(ProcessManageCandidate *candidate);

extern "C" int ValidateProcessTargetConfig(const ProcessTargetConfig *config);
extern "C" int BuildProcessTargetConfigFromParam(const ProcessParam *param, ProcessTargetConfig *config);
extern "C" void SetGroupedProcessConfig(ProcessAttr *attr, pid_t pid, const NumaBitmap *nodeBitmap,
                                         const GroupMigrationPolicy *policy);
extern "C" bool IsAllL2NodePidInState(enum ProcessState state, int l2Node);

class ScopedMigrationPeriod {
public:
    explicit ScopedMigrationPeriod(uint32_t period) : previous_(g_processManager.migPeriod)
    {
        g_processManager.migPeriod = period;
    }

    ~ScopedMigrationPeriod()
    {
        g_processManager.migPeriod = previous_;
    }

private:
    uint32_t previous_;
};

class ScopedPageSize {
public:
    explicit ScopedPageSize(uint32_t pageSize)
        : normalPageSize_(g_pageSizeNormal),
          trackingPageSize_(g_processManager.tracking.pageSize)
    {
        g_pageSizeNormal = pageSize;
        g_processManager.tracking.pageSize = pageSize;
    }

    ~ScopedPageSize()
    {
        g_pageSizeNormal = normalPageSize_;
        g_processManager.tracking.pageSize = trackingPageSize_;
    }

private:
    uint32_t normalPageSize_;
    uint32_t trackingPageSize_;
};

static int AddAffinityLocalForTest(pid_t pid, uint32_t *nodeBitmap);
static int AddCandidateResidentForTest(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                       uint64_t numaPages[SMAP_MAX_NUMNODES]);
static int AddEmptyCandidateResidentForTest(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                            uint64_t numaPages[SMAP_MAX_NUMNODES]);
static int RestagePendingDuringObservation(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                           uint64_t numaPages[SMAP_MAX_NUMNODES]);
static ProcessAttr *g_restagedAttr = nullptr;
static int AddUnexpectedRemoteResidentForTest(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                              uint64_t numaPages[SMAP_MAX_NUMNODES]);
static int AddPairRemoteResidentForTest(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                        uint64_t numaPages[SMAP_MAX_NUMNODES]);

static int fake_sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t *mask)
{
    (void)pid;
    (void)cpusetsize;
    *mask = g_fake_cpu_mask;
    return 0;
}

static ProcessAttr *PmHeadAttr(struct ProcessManager *pm)
{
    for (int i = 0; i < MAX_PID_SLOTS; i++) {
        if (pm->slots[i].attr != nullptr) {
            return pm->slots[i].attr;
        }
    }
    return nullptr;
}

class ManageTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        cout << "[Phase SetUp Begin]" << endl;
        memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
        cout << "[Phase SetUp End]" << endl;
    }
    void TearDown() override
    {
        cout << "[Phase TearDown Begin]" << endl;
        GlobalMockObject::verify();
        memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
        cout << "[Phase TearDown End]" << endl;
    }
};

TEST_F(ManageTest, TestPidSlotGetRefByAttr)
{
    ProcessAttr attr = {};
    ProcessAttr other = {};
    ASSERT_EQ(0, PidSlotAdd(&g_processManager, &attr));

    EXPECT_EQ(nullptr, PidSlotGetRefByAttr(nullptr));
    EXPECT_EQ(nullptr, PidSlotGetRefByAttr(&other));
    EXPECT_EQ(1, EnvAtomicRead(&g_processManager.slots[0].refs));

    struct PidSlot *slot = PidSlotGetRefByAttr(&attr);
    ASSERT_EQ(&g_processManager.slots[0], slot);
    EXPECT_EQ(2, EnvAtomicRead(&slot->refs));
    PidSlotReleaseRefs(&slot, 1);
    EXPECT_EQ(1, EnvAtomicRead(&g_processManager.slots[0].refs));
}

TEST_F(ManageTest, TestRemoteNumaInfoInit)
{
    g_processManager.remoteNumaInfo.usedInfo[0].size = 10;
    RemoteNumaInfoInit();
    EXPECT_EQ(0, g_processManager.remoteNumaInfo.usedInfo[0].size);
}

TEST_F(ManageTest, TestInitAndClearProcessTargetConfig)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_MEMSIZE_MODE;
    config.count = 1;
    config.targets[0].remoteNid = 4;
    config.targets[0].ratio = 50;
    config.targets[0].memSizeKB = 2048;

    InitProcessTargetConfig(&config);
    EXPECT_EQ(MIG_RATIO_MODE, config.migrateMode);
    EXPECT_EQ(NUMA_NO_NODE, config.sourceLocalNid);
    EXPECT_EQ(0U, config.count);
    EXPECT_EQ(0, config.targets[0].remoteNid);
    EXPECT_EQ(0U, config.targets[0].ratio);
    EXPECT_EQ(0U, config.targets[0].memSizeKB);

    config.count = 1;
    config.targets[0].remoteNid = 5;
    ClearProcessTargetConfig(&config);
    EXPECT_EQ(NUMA_NO_NODE, config.sourceLocalNid);
    EXPECT_EQ(0U, config.count);
    EXPECT_EQ(0, config.targets[0].remoteNid);

    InitProcessTargetConfig(nullptr);
    ClearProcessTargetConfig(nullptr);
}

TEST_F(ManageTest, TestCopyProcessTargetConfig)
{
    ProcessTargetConfig source = {};
    source.migrateMode = MIG_MEMSIZE_MODE;
    source.sourceLocalNid = 1;
    source.count = 2;
    source.targets[0] = {4, 0, 2048};
    source.targets[1] = {5, 0, 4096};
    ProcessTargetConfig dest = {};

    EXPECT_EQ(0, CopyProcessTargetConfig(&dest, &source));
    EXPECT_EQ(MIG_MEMSIZE_MODE, dest.migrateMode);
    EXPECT_EQ(1, dest.sourceLocalNid);
    EXPECT_EQ(2U, dest.count);
    EXPECT_EQ(4, dest.targets[0].remoteNid);
    EXPECT_EQ(2048U, dest.targets[0].memSizeKB);
    EXPECT_EQ(5, dest.targets[1].remoteNid);
    EXPECT_EQ(4096U, dest.targets[1].memSizeKB);

    source.targets[0].memSizeKB = 8192;
    EXPECT_EQ(2048U, dest.targets[0].memSizeKB);

    EXPECT_EQ(-EINVAL, CopyProcessTargetConfig(nullptr, &source));
    EXPECT_EQ(-EINVAL, CopyProcessTargetConfig(&dest, nullptr));

    source.count = SMAP_MAX_NUMNODES + 1;
    EXPECT_EQ(-EINVAL, CopyProcessTargetConfig(&dest, &source));
    source.count = 0;
    source.migrateMode = static_cast<MigrateMode>(-1);
    EXPECT_EQ(-EINVAL, CopyProcessTargetConfig(&dest, &source));
}

TEST_F(ManageTest, TestRemoveProcessRemoteTarget)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_MEMSIZE_MODE;
    config.sourceLocalNid = 2;
    config.count = 2;
    config.targets[0] = {4, 0, 2048};
    config.targets[1] = {6, 0, 4096};

    EXPECT_TRUE(RemoveProcessRemoteTarget(&config, 4));
    EXPECT_EQ(2, config.sourceLocalNid);
    EXPECT_EQ(1U, config.count);
    EXPECT_EQ(6, config.targets[0].remoteNid);
    EXPECT_EQ(0, config.targets[1].remoteNid);
    EXPECT_FALSE(RemoveProcessRemoteTarget(&config, 4));
    EXPECT_FALSE(RemoveProcessRemoteTarget(nullptr, 6));

    EXPECT_TRUE(RemoveProcessRemoteTarget(&config, 6));
    EXPECT_EQ(NUMA_NO_NODE, config.sourceLocalNid);

    config.count = SMAP_MAX_NUMNODES + 1;
    EXPECT_FALSE(RemoveProcessRemoteTarget(&config, 6));
}

TEST_F(ManageTest, TestMoveProcessRemoteTarget)
{
    ProcessTargetConfig ratioConfig = {};
    ratioConfig.migrateMode = MIG_RATIO_MODE;
    ratioConfig.count = 2;
    ratioConfig.targets[0] = {3, 60, 0};
    ratioConfig.targets[1] = {8, 40, 0};

    EXPECT_EQ(0, MoveProcessRemoteTarget(&ratioConfig, 3, 12, 60, 60));
    EXPECT_EQ(2U, ratioConfig.count);
    EXPECT_EQ(12, ratioConfig.targets[0].remoteNid);
    EXPECT_EQ(60U, ratioConfig.targets[0].ratio);
    EXPECT_EQ(8, ratioConfig.targets[1].remoteNid);

    ProcessTargetConfig memSizeConfig = {};
    memSizeConfig.migrateMode = MIG_MEMSIZE_MODE;
    memSizeConfig.count = 2;
    memSizeConfig.targets[0] = {3, 0, 8192};
    memSizeConfig.targets[1] = {12, 0, 4096};

    EXPECT_EQ(0, MoveProcessRemoteTarget(&memSizeConfig, 3, 12, 4096, 0));
    EXPECT_EQ(2U, memSizeConfig.count);
    EXPECT_EQ(4096U, memSizeConfig.targets[0].memSizeKB);
    EXPECT_EQ(8192U, memSizeConfig.targets[1].memSizeKB);
    EXPECT_EQ(-ERANGE, MoveProcessRemoteTarget(&memSizeConfig, 3, 12, 8192, 0));
    EXPECT_EQ(-ENOENT, MoveProcessRemoteTarget(&memSizeConfig, 4, 12, 1, 0));
}

TEST_F(ManageTest, TestUpdateManagedProcessTrackingModeKeepsMigrationConfig)
{
    ProcessAttr attr = {};
    attr.state = PROC_IDLE;
    attr.scanType = NORMAL_SCAN;
    attr.migrateMode = MIG_MEMSIZE_MODE;
    attr.remoteNumaCnt = 2;
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 2;
    attr.targetConfig.targets[0] = {4, 0, 2048};
    attr.targetConfig.targets[1] = {6, 0, 4096};
    attr.migrateParam[0] = {4, 2048};
    attr.migrateParam[1] = {6, 4096};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(BIT(0) | BIT(1) | BIT(4) | BIT(6));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 123;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 6) = 456;

    // Migration must be explicitly disabled before changing away from NORMAL_SCAN.
    EXPECT_EQ(-EBUSY, UpdateManagedProcessTrackingMode(&attr, HAM_SCAN, 200, 60));
    attr.state = PROC_MOVE;
    EXPECT_EQ(0, UpdateManagedProcessTrackingMode(&attr, HAM_SCAN, 200, 60));
    EXPECT_EQ(HAM_SCAN, attr.scanType);
    EXPECT_EQ(PROC_MOVE, attr.state);
    EXPECT_EQ(200U, attr.scanTime);
    EXPECT_EQ(60U, attr.duration);
    EXPECT_TRUE(attr.isFirstScan);
    EXPECT_EQ(MIG_MEMSIZE_MODE, attr.migrateMode);
    EXPECT_EQ(2, attr.remoteNumaCnt);
    EXPECT_EQ(2U, attr.targetConfig.count);
    EXPECT_EQ(4, attr.targetConfig.targets[0].remoteNid);
    EXPECT_EQ(6, attr.targetConfig.targets[1].remoteNid);
    EXPECT_EQ(0x53U, attr.numaAttr.numaNodes.bits[0]);
    EXPECT_EQ(0x3U, attr.managedLocalState.managedLocalMask);
    EXPECT_EQ(123U, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ(456U, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 6));

    EXPECT_EQ(0, UpdateManagedProcessTrackingMode(&attr, NORMAL_SCAN, 400, 120));
    EXPECT_EQ(NORMAL_SCAN, attr.scanType);
    EXPECT_EQ(PROC_MOVE, attr.state);
    EXPECT_EQ(400U, attr.scanTime);
    EXPECT_EQ(120U, attr.duration);
    // Updating NORMAL_SCAN again must also replace the previous periods.
    EXPECT_EQ(0, UpdateManagedProcessTrackingMode(&attr, NORMAL_SCAN, 500, 5000));
    EXPECT_EQ(500U, attr.scanTime);
    EXPECT_EQ(5000U, attr.duration);
    EXPECT_EQ(2U, attr.targetConfig.count);
    EXPECT_EQ(4, attr.targetConfig.targets[0].remoteNid);
    EXPECT_EQ(6, attr.targetConfig.targets[1].remoteNid);
    EXPECT_EQ(123U, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ(456U, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 6));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestUpdateManagedProcessTrackingModeRejectsMigratingProcess)
{
    ProcessAttr attr = {};
    attr.state = PROC_MIGRATE;
    attr.scanType = NORMAL_SCAN;
    attr.scanTime = 200;
    attr.duration = 60;

    EXPECT_EQ(-EBUSY, UpdateManagedProcessTrackingMode(&attr, HAM_SCAN, 400, 120));
    EXPECT_EQ(PROC_MIGRATE, attr.state);
    EXPECT_EQ(NORMAL_SCAN, attr.scanType);
    EXPECT_EQ(200U, attr.scanTime);
    EXPECT_EQ(60U, attr.duration);
}

TEST_F(ManageTest, TestUpdateManagedProcessTrackingModeRejectsActiveMigration)
{
    ProcessAttr attr = {};
    attr.state = PROC_IDLE;
    attr.scanType = NORMAL_SCAN;
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {4, 0, 2048};

    EXPECT_EQ(-EBUSY, UpdateManagedProcessTrackingMode(&attr, HAM_SCAN, 400, 120));
    EXPECT_EQ(PROC_IDLE, attr.state);
    EXPECT_EQ(NORMAL_SCAN, attr.scanType);
}

TEST_F(ManageTest, TestUpdateManagedProcessTrackingModeKeepsMigrationDisabled)
{
    ProcessAttr attr = {};
    attr.state = PROC_MOVE;
    attr.scanType = NORMAL_SCAN;
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {4, 0, 2048};

    EXPECT_EQ(0, UpdateManagedProcessTrackingMode(&attr, NORMAL_SCAN, 400, 120));
    EXPECT_EQ(PROC_MOVE, attr.state);
    EXPECT_EQ(0, UpdateManagedProcessTrackingMode(&attr, HAM_SCAN, 400, 120));
    EXPECT_EQ(PROC_MOVE, attr.state);
}

TEST_F(ManageTest, TestFindProcessRemoteTarget)
{
    ProcessTargetConfig config = {};
    config.count = 2;
    config.targets[0] = {4, 25, 0};
    config.targets[1] = {7, 50, 0};

    const ProcessRemoteTarget *target = FindProcessRemoteTarget(&config, 7);
    ASSERT_NE(nullptr, target);
    EXPECT_EQ(50U, target->ratio);
    EXPECT_EQ(nullptr, FindProcessRemoteTarget(&config, 6));
    EXPECT_EQ(nullptr, FindProcessRemoteTarget(nullptr, 7));

    config.count = SMAP_MAX_NUMNODES + 1;
    EXPECT_EQ(nullptr, FindProcessRemoteTarget(&config, 7));
}

TEST_F(ManageTest, TestInitProcessMigrationTargetState)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.targetConfig.count = 1;
    attr.pendingTargetConfig.count = 1;
    attr.pendingTargetConfigValid = true;
    attr.pendingIgnoreRemoteCapacity = true;
    attr.pendingSeq = 7;
    attr.syncWaitRemoteEmpty = true;
    attr.syncWaitRemoteEmptySnapshotValid = true;
    attr.managedLocalState.managedLocalMask = 0xf;
    attr.managedLocalState.accountLocalMask[0] = 0x1;

    InitProcessMigrationTargetState(&attr);
    EXPECT_EQ(123, attr.pid);
    EXPECT_EQ(0U, attr.targetConfig.count);
    EXPECT_EQ(0U, attr.pendingTargetConfig.count);
    EXPECT_FALSE(attr.pendingTargetConfigValid);
    EXPECT_FALSE(attr.pendingIgnoreRemoteCapacity);
    EXPECT_EQ(0U, attr.pendingSeq);
    EXPECT_FALSE(attr.syncWaitRemoteEmpty);
    EXPECT_FALSE(attr.syncWaitRemoteEmptySnapshotValid);
    EXPECT_EQ(0U, attr.managedLocalState.managedLocalMask);
    EXPECT_EQ(0U, attr.managedLocalState.accountLocalMask[0]);

    InitProcessMigrationTargetState(nullptr);
}

TEST_F(ManageTest, TestRefreshManagedLocalStatePeriodicExpansion)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(BIT(0) | BIT(1));
    CPU_ZERO(&g_fake_cpu_mask);
    CPU_SET(1, &g_fake_cpu_mask);
    MOCKER(sched_getaffinity).expects(once()).will(invoke(fake_sched_getaffinity));
    MOCKER(GetNodeFromCpu).expects(once()).will(returnValue(2));

    EXPECT_EQ(0, RefreshManagedLocalState(&attr, false));
    EXPECT_EQ(BIT(2), attr.managedLocalState.observedLocalMask);
    EXPECT_EQ(BIT(0) | BIT(1) | BIT(2), attr.managedLocalState.managedLocalMask);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestRefreshManagedLocalStatePeriodicUsesCachedAffinity)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.managedLocalState.managedLocalMask = BIT(0);
    attr.managedLocalState.affinityLocalMask = BIT(1);
    attr.managedLocalState.affinityValid = true;
    attr.managedLocalState.affinitySampled = true;
    attr.walkPage.nrPages[2] = 10;
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    ScopedMigrationPeriod refreshPeriod(DEFAULT_MIGRATE_PERIOD);
    MOCKER(SetLocalNumaByCpu).expects(never());

    EXPECT_EQ(0, RefreshManagedLocalState(&attr, false));
    EXPECT_EQ(BIT(1), attr.managedLocalState.affinityLocalMask);
    EXPECT_EQ(BIT(1) | BIT(2), attr.managedLocalState.observedLocalMask);
    EXPECT_EQ(BIT(0) | BIT(1) | BIT(2), attr.managedLocalState.managedLocalMask);
    EXPECT_EQ(DEFAULT_MIGRATE_PERIOD, attr.managedLocalState.affinityRefreshElapsedMs);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestRefreshManagedLocalStatePeriodicRefreshesDueAffinity)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.managedLocalState.managedLocalMask = BIT(0);
    attr.managedLocalState.affinityLocalMask = BIT(0);
    attr.managedLocalState.affinityRefreshElapsedMs =
        MANAGED_LOCAL_AFFINITY_REFRESH_INTERVAL_MS - DEFAULT_MIGRATE_PERIOD;
    attr.managedLocalState.affinityValid = true;
    attr.managedLocalState.affinitySampled = true;
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    ScopedMigrationPeriod refreshPeriod(DEFAULT_MIGRATE_PERIOD);
    CPU_ZERO(&g_fake_cpu_mask);
    CPU_SET(1, &g_fake_cpu_mask);
    MOCKER(sched_getaffinity).expects(once()).will(invoke(fake_sched_getaffinity));
    MOCKER(GetNodeFromCpu).expects(once()).will(returnValue(3));

    EXPECT_EQ(0, RefreshManagedLocalState(&attr, false));
    EXPECT_EQ(BIT(3), attr.managedLocalState.affinityLocalMask);
    EXPECT_EQ(BIT(3), attr.managedLocalState.observedLocalMask);
    EXPECT_EQ(0U, attr.managedLocalState.affinityRefreshElapsedMs);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestRefreshManagedLocalStateAffinityFailureKeepsCache)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.managedLocalState.managedLocalMask = BIT(1);
    attr.managedLocalState.affinityLocalMask = BIT(1);
    attr.managedLocalState.affinityRefreshElapsedMs = MANAGED_LOCAL_AFFINITY_REFRESH_INTERVAL_MS;
    attr.managedLocalState.affinityValid = true;
    attr.managedLocalState.affinitySampled = true;
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    ScopedMigrationPeriod refreshPeriod(DEFAULT_MIGRATE_PERIOD);
    MOCKER(sched_getaffinity).expects(once()).will(returnValue(-1));

    EXPECT_EQ(0, RefreshManagedLocalState(&attr, false));
    EXPECT_EQ(BIT(1), attr.managedLocalState.affinityLocalMask);
    EXPECT_EQ(BIT(1), attr.managedLocalState.observedLocalMask);
    EXPECT_EQ(BIT(1), attr.managedLocalState.managedLocalMask);
    EXPECT_EQ(0U, attr.managedLocalState.affinityRefreshElapsedMs);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestRefreshManagedLocalStateAffinityFailureBacksOff)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.walkPage.nrPages[2] = 10;
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    ScopedMigrationPeriod refreshPeriod(DEFAULT_MIGRATE_PERIOD);
    MOCKER(sched_getaffinity).expects(once()).will(returnValue(-1));

    EXPECT_EQ(0, RefreshManagedLocalState(&attr, false));
    EXPECT_TRUE(attr.managedLocalState.affinitySampled);
    EXPECT_FALSE(attr.managedLocalState.affinityValid);
    EXPECT_EQ(BIT(2), attr.managedLocalState.observedLocalMask);

    EXPECT_EQ(0, RefreshManagedLocalState(&attr, false));
    EXPECT_EQ(BIT(2), attr.managedLocalState.observedLocalMask);
    EXPECT_EQ(DEFAULT_MIGRATE_PERIOD, attr.managedLocalState.affinityRefreshElapsedMs);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestRefreshManagedLocalStateFullReplacementShrinks)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(BIT(0) | BIT(1));
    CPU_ZERO(&g_fake_cpu_mask);
    CPU_SET(1, &g_fake_cpu_mask);
    MOCKER(sched_getaffinity).expects(once()).will(invoke(fake_sched_getaffinity));
    MOCKER(GetNodeFromCpu).expects(once()).will(returnValue(0));

    EXPECT_EQ(0, RefreshManagedLocalState(&attr, true));
    EXPECT_EQ(BIT(0), attr.managedLocalState.observedLocalMask);
    EXPECT_EQ(BIT(0), attr.managedLocalState.managedLocalMask);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestRefreshManagedLocalStateKeepsAccountLocal)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.managedLocalState.managedLocalMask = BIT(1);
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 3, 6) = 10;
    g_processManager.nrLocalNuma = 4;
    CPU_ZERO(&g_fake_cpu_mask);
    CPU_SET(1, &g_fake_cpu_mask);
    MOCKER(sched_getaffinity).expects(once()).will(invoke(fake_sched_getaffinity));
    MOCKER(GetNodeFromCpu).expects(once()).will(returnValue(0));

    EXPECT_EQ(0, RefreshManagedLocalState(&attr, true));
    EXPECT_EQ(BIT(3), attr.managedLocalState.accountLocalMask[6]);
    EXPECT_EQ(BIT(0) | BIT(3), attr.managedLocalState.managedLocalMask);
    FreeProcessAttrArrays(&attr);
}

static int RefreshPeriodicManagedLocalCandidate(ProcessAttr *attr, bool fullReplacement)
{
    EXPECT_FALSE(fullReplacement);
    attr->managedLocalState.managedLocalMask = BIT(0) | BIT(2);
    attr->managedLocalState.observedLocalMask = BIT(2);
    attr->managedLocalState.residentLocalMask = BIT(2);
    return 0;
}

static int RefreshUnchangedManagedLocalCandidate(ProcessAttr *attr, bool fullReplacement)
{
    EXPECT_FALSE(fullReplacement);
    attr->managedLocalState.managedLocalMask = BIT(0);
    attr->managedLocalState.residentLocalMask = BIT(0);
    return 0;
}

TEST_F(ManageTest, TestRefreshManagedLocalStatePeriodicPublishesLocalStateOnly)
{
    ProcessAttr attr = {};
    g_processManager.nrLocalNuma = 4;
    attr.pid = 123;
    attr.scanType = NORMAL_SCAN;
    attr.scanTime = 100;
    attr.type = VM_TYPE;
    attr.numaAttr.numaNodes = BmFromWord(BIT(0) | BIT(4));
    attr.managedLocalState.managedLocalMask = BIT(0);

    MOCKER(RefreshManagedLocalState).expects(once()).will(invoke(RefreshPeriodicManagedLocalCandidate));
    /* Kernel tracks all nodes by topology; no per-cycle tracking-scope ioctl. */
    MOCKER(AccessIoctlAddPid).expects(never());

    EXPECT_EQ(0, RefreshManagedLocalStatePeriodic(&attr));
    EXPECT_EQ(BIT(0) | BIT(2), attr.managedLocalState.managedLocalMask);
    EXPECT_EQ(BIT(0) | BIT(4), attr.numaAttr.numaNodes.bits[0]);
}

TEST_F(ManageTest, TestRefreshManagedLocalStatePeriodicNoIoctlOnSuccess)
{
    ProcessAttr attr = {};
    g_processManager.nrLocalNuma = 4;
    attr.pid = 123;
    attr.scanType = NORMAL_SCAN;
    attr.scanTime = 100;
    attr.numaAttr.numaNodes = BmFromWord(BIT(0) | BIT(4));
    attr.managedLocalState.managedLocalMask = BIT(0);

    MOCKER(RefreshManagedLocalState).expects(once()).will(invoke(RefreshPeriodicManagedLocalCandidate));
    MOCKER(AccessIoctlAddPid).expects(never());

    EXPECT_EQ(0, RefreshManagedLocalStatePeriodic(&attr));
    EXPECT_EQ(BIT(0) | BIT(2), attr.managedLocalState.managedLocalMask);
    EXPECT_EQ(BIT(0) | BIT(4), attr.numaAttr.numaNodes.bits[0]);
}

TEST_F(ManageTest, TestRefreshManagedLocalStatePeriodicSkipsUnchangedBitmap)
{
    ProcessAttr attr = {};
    g_processManager.nrLocalNuma = 4;
    attr.pid = 123;
    attr.scanType = NORMAL_SCAN;
    attr.scanTime = 100;
    attr.numaAttr.numaNodes = BmFromWord(BIT(0) | BIT(4));
    attr.managedLocalState.managedLocalMask = BIT(0);

    MOCKER(RefreshManagedLocalState).expects(once()).will(invoke(RefreshUnchangedManagedLocalCandidate));
    MOCKER(AccessIoctlAddPid).expects(never());

    EXPECT_EQ(0, RefreshManagedLocalStatePeriodic(&attr));
    EXPECT_EQ(BIT(0), attr.managedLocalState.residentLocalMask);
    EXPECT_EQ(BIT(0) | BIT(4), attr.numaAttr.numaNodes.bits[0]);
}

TEST_F(ManageTest, TestConfigureMigrationTargetsStagesWhileMigrating)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.state = PROC_MIGRATE;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {4, 25, 0};
    attr.migrateMode = MIG_RATIO_MODE;
    attr.remoteNumaCnt = 1;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.initRemoteMemRatio, 0, 4) = 25;
    attr.numaAttr.numaNodes = BmFromWord(0x11);
    attr.managedLocalState.managedLocalMask = 0x1;

    ProcessTargetConfig config = {};
    config.migrateMode = MIG_MEMSIZE_MODE;
    config.sourceLocalNid = NUMA_NO_NODE;
    config.count = 1;
    config.targets[0] = {5, 0, 4096};
    g_processManager.nrLocalNuma = 4;
    MOCKER(SetLocalNumaByCpu).expects(never());
    MOCKER(GetProcessNumaMapsObservation).expects(never());

    int ret = ConfigureMigrationTargets(&attr, &config);
    EXPECT_EQ(0, ret);
    EXPECT_TRUE(attr.pendingTargetConfigValid);
    EXPECT_FALSE(attr.pendingIgnoreRemoteCapacity);
    EXPECT_EQ(4, attr.targetConfig.targets[0].remoteNid);
    EXPECT_EQ(MIG_RATIO_MODE, attr.migrateMode);
    EXPECT_EQ(25, NM_AT(attr.strategyAttr.initRemoteMemRatio, 0, 4));
    EXPECT_EQ(0x1U, attr.managedLocalState.managedLocalMask);
    EXPECT_EQ(5, attr.pendingTargetConfig.targets[0].remoteNid);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestApplyPendingMigrationTargets)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.type = VM_TYPE;
    attr.state = PROC_MIGRATE;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {4, 25, 0};
    attr.pendingTargetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.pendingTargetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.pendingTargetConfig.count = 1;
    attr.pendingTargetConfig.targets[0] = {5, 0, 4096};
    attr.pendingTargetConfigValid = true;
    attr.pendingIgnoreRemoteCapacity = true;

    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0x1);
    g_pageSizeNormal = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    MOCKER(SetLocalNumaByCpu).expects(once()).will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddEmptyCandidateResidentForTest));
    MOCKER(GetPidNumaPagesFromNumaMaps).expects(never());
    /* Kernel tracks all nodes by topology; applying pending targets needs no ioctl. */
    MOCKER(AccessIoctlAddPid).expects(never());
    MOCKER(SyncAllProcessConfig).expects(once()).will(returnValue(0));

    int ret = ApplyPendingMigrationTargets(&attr);
    EXPECT_EQ(0, ret);
    EXPECT_FALSE(attr.pendingTargetConfigValid);
    EXPECT_EQ(0U, attr.pendingTargetConfig.count);
    EXPECT_EQ(MIG_MEMSIZE_MODE, attr.targetConfig.migrateMode);
    EXPECT_EQ(5, attr.targetConfig.targets[0].remoteNid);
    EXPECT_EQ(MIG_MEMSIZE_MODE, attr.migrateMode);
    EXPECT_EQ(1, attr.remoteNumaCnt);
    EXPECT_TRUE(attr.ignoreRemoteCapacity);
    EXPECT_FALSE(attr.pendingIgnoreRemoteCapacity);
    EXPECT_EQ(0x21U, attr.numaAttr.numaNodes.bits[0]);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestApplyPendingMigrationTargetsKeepsRestagedConfig)
{
    ProcessAttr attr = {};
    attr.pid = 123;
    attr.type = VM_TYPE;
    attr.state = PROC_MIGRATE;
    attr.pendingTargetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.pendingTargetConfig.count = 1;
    attr.pendingTargetConfig.targets[0] = {5, 0, 4096};
    attr.pendingTargetConfigValid = true;
    attr.pendingSeq = 1;

    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0x1);
    g_pageSizeNormal = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_restagedAttr = &attr;
    MOCKER(SetLocalNumaByCpu).expects(once()).will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(RestagePendingDuringObservation));
    MOCKER(AccessIoctlAddPid).expects(never());
    MOCKER(SyncAllProcessConfig).expects(once()).will(returnValue(0));

    EXPECT_EQ(0, ApplyPendingMigrationTargets(&attr));
    g_restagedAttr = nullptr;
    EXPECT_EQ(5, attr.targetConfig.targets[0].remoteNid);
    EXPECT_TRUE(attr.pendingTargetConfigValid);
    EXPECT_EQ(6, attr.pendingTargetConfig.targets[0].remoteNid);
    EXPECT_EQ(2U, attr.pendingSeq);
    FreeProcessAttrArrays(&attr);
}

extern "C" errno_t memset_s(void *dest, size_t destMax, int c, size_t count);
extern "C" int ProcessManagerInit(uint32_t pageType);
extern "C" int EnvMutexInit(EnvMutex *mutex);
TEST_F(ManageTest, TestProcessManagerInit)
{
    uint32_t period;
    int ret = 0;
    uint32_t pageType = PAGETYPE_NORMAL;
    MOCKER(memset_s).stubs().will(returnValue(1));
    ret = ProcessManagerInit(pageType);
    EXPECT_EQ(-1, ret);

    GlobalMockObject::verify();
    ret = ProcessManagerInit(pageType);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(PROCESS_LIGHT_STABLE_MIGRATE_CYCLE, g_processManager.migPeriod);
}

TEST_F(ManageTest, TestProcessManagerInitTwo)
{
    uint32_t period;
    int ret = 0;
    uint32_t pageType = PAGETYPE_HUGE;
    MOCKER(EnvMutexInit).stubs().will(returnValue(0));
    EnvAtomicSet(&g_processManager.scanMigrateStop, 1);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, (ProcessAttr *)&period);
    ret = ProcessManagerInit(pageType);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(DEFAULT_MIGRATE_PERIOD, g_processManager.migPeriod);
    EXPECT_EQ(nullptr, PmHeadAttr(&g_processManager));
}

TEST_F(ManageTest, TestLoadMangerNrProcessNum)
{
    g_processManager.nr[PROCESS_TYPE] = 1;
    int ret = LoadMangerNrProcessNum();
    EXPECT_EQ(1, ret);
}

TEST_F(ManageTest, TestLoadMangerNrVmNum)
{
    g_processManager.nr[VM_TYPE] = 1;
    int ret = LoadMangerNrVmNum();
    EXPECT_EQ(1, ret);
}

extern "C" int sscanf_s(const char *buffer, const char *format, ...);
extern "C" int snprintf_s(char *strDest, unsigned long destMax, unsigned long count, const char *format, ...);
extern "C" int access(const char *__name, int __type);
TEST_F(ManageTest, TestPidIsValid)
{
    bool ret;

    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(access).stubs().will(returnValue(0));
    ret = PidIsValid(1);
    EXPECT_EQ(ret, true);
    GlobalMockObject::verify();
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(-1));
    ret = PidIsValid(1);
    EXPECT_EQ(ret, false);
}

TEST_F(ManageTest, TestPidIsValidZombie)
{
    /* 存活进程必须有效 */
    EXPECT_TRUE(PidIsValid(getpid()));

    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        _exit(0);
    }
    /* 轮询等待子进程退出成为僵尸（已退出未回收），不依赖 waitid 的 WEXITED/WNOWAIT 宏 */
    bool zombie = false;
    for (int i = 0; i < 1000 && !zombie; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/status", pid);
        FILE *fp = fopen(path, "r");
        if (fp != nullptr) {
            char line[256];
            while (fgets(line, sizeof(line), fp) != nullptr) {
                if (strncmp(line, "State:", 6) == 0 && strchr(line, 'Z') != nullptr) {
                    zombie = true;
                    break;
                }
            }
            fclose(fp);
        }
        if (!zombie) {
            usleep(1000);
        }
    }
    ASSERT_TRUE(zombie);
    EXPECT_FALSE(PidIsValid(pid));

    int status = 0;
    EXPECT_EQ(pid, waitpid(pid, &status, 0));
}

extern "C" int snprintf_s(char *strDest, unsigned long destMax, unsigned long count, const char *format, ...);
extern "C" FILE *fopen(const char *__restrict __filename, const char *__restrict __modes);
extern "C" FILE *popen(const char *command, const char *type);
extern "C" int pclose(FILE *stream);
extern "C" int fclose(FILE *__stream);
extern "C" char *fgets(char *__restrict __s, int __n, FILE *__restrict __stream);
extern "C" int strncmp(const char *cs, const char *ct, size_t count);
extern "C" int GetPidTypeFromComm(pid_t pid);
TEST_F(ManageTest, TestGetPidTypeFromCommPath)
{
    int ret;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(-1));
    ret = GetPidTypeFromComm(1);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(fopen).stubs().will(returnValue(static_cast<FILE *>(nullptr)));
    /* 进程不存在（ENOENT）按 -ESRCH 返回 */
    errno = ENOENT;
    ret = GetPidTypeFromComm(1);
    EXPECT_EQ(-ESRCH, ret);

    GlobalMockObject::verify();
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(fopen).stubs().will(returnValue(static_cast<FILE *>(nullptr)));
    /* 其他打开失败场景仍按 -EINVAL 返回 */
    errno = EACCES;
    ret = GetPidTypeFromComm(1);
    EXPECT_EQ(-EINVAL, ret);
}

/* 模拟comm文件内容：第一行(header被跳过)，第二行"1"(非KVM名)，随后EOF */
static char *FakeFgetsProcessComm(char *s, int n, FILE *stream)
{
    static int callCnt = 0;
    (void)n;
    (void)stream;
    if (callCnt == 0) {
        callCnt++;
        s[0] = 'h';
        s[1] = '\0';
        return s;
    }
    if (callCnt == 1) {
        callCnt++;
        s[0] = '1';
        s[1] = '\0';
        return s;
    }
    return nullptr;
}

TEST_F(ManageTest, TestGetPidTypeFromCommFile)
{
    int ret;

    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    static FILE fake_file;
    MOCKER(fopen).stubs().will(returnValue(&fake_file));
    MOCKER(fgets).stubs().will(returnValue(static_cast<char *>(nullptr)));
    MOCKER(fclose).stubs().will(returnValue(0));
    ret = GetPidTypeFromComm(1);
    EXPECT_EQ(-1, ret);

    GlobalMockObject::verify();
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(fopen).stubs().will(returnValue(&fake_file));
    MOCKER(fgets).stubs().will(invoke(FakeFgetsProcessComm));
    MOCKER(fclose).stubs().will(returnValue(0));
    ret = GetPidTypeFromComm(1);
    EXPECT_EQ(0, ret);
}

extern "C" int DetectPidType(pid_t pid);
TEST_F(ManageTest, TestDetectPidType)
{
    int ret;
    pid_t pid;
    MOCKER(PidIsValid).stubs().will(returnValue(false));
    ret = DetectPidType(pid);
    EXPECT_EQ(-ESRCH, ret);

    GlobalMockObject::verify();
    MOCKER(PidIsValid).stubs().will(returnValue(true));
    MOCKER(GetPidTypeFromComm).stubs().will(returnValue(-EINVAL));
    ret = DetectPidType(pid);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    MOCKER(PidIsValid).stubs().will(returnValue(true));
    /* TOCTOU 窗口内进程退出时透传 -ESRCH */
    MOCKER(GetPidTypeFromComm).stubs().will(returnValue(-ESRCH));
    ret = DetectPidType(pid);
    EXPECT_EQ(-ESRCH, ret);
}

extern "C" ProcessAttr *GetProcessAttr(pid_t pid);
TEST_F(ManageTest, TestGetProcessAttr)
{
    ProcessAttr *ret, current;
    current.pid = 123;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &current);
    ret = GetProcessAttr(123);
    EXPECT_EQ(123, ret->pid);
}

extern "C" int ParseMmapType(pid_t pid, MmapType *mmapType);
extern "C" int ReadCmdlineByPid(pid_t pid, char *buf, int len);

/* cmdline 无 share 字段(非 shared 虚机)：各参数以 \0 分隔 */
static const char CMD_PRIVATE[] =
    "qemu-system-aarch64\0-name guest=vm1\0-object memory-backend-file,id=ram0,size=2G,mem-path=/dev/hugepages\0";
/* cmdline 含 JSON 形式 \"share\":true(shared 虚机) */
static const char CMD_SHARED[] =
    "qemu-system-aarch64\0-name guest=vm1\0-object {\"qom-type\":\"memory-backend-file\",\"share\":true}\0";

static int MockReadCmdlinePrivate(pid_t pid, char *buf, int len)
{
    (void)pid;
    return memcpy_s(buf, len, CMD_PRIVATE, sizeof(CMD_PRIVATE) - 1) == EOK ? 0 : -EINVAL;
}

static int MockReadCmdlineShared(pid_t pid, char *buf, int len)
{
    (void)pid;
    return memcpy_s(buf, len, CMD_SHARED, sizeof(CMD_SHARED) - 1) == EOK ? 0 : -EINVAL;
}

static int MockReadCmdlineFail(pid_t pid, char *buf, int len)
{
    (void)pid;
    (void)buf;
    (void)len;
    return -EIO;
}

TEST_F(ManageTest, TestParseMmapTypeFailed)
{
    MmapType mmapType = (MmapType)0;
    MOCKER(ReadCmdlineByPid).stubs().will(invoke(MockReadCmdlineFail));
    int ret = ParseMmapType(1, &mmapType);
    EXPECT_EQ(-EINVAL, ret);
    EXPECT_EQ(MMAP_SHARED, mmapType); /* 读失败保守置 SHARED */
}

TEST_F(ManageTest, TestParseMmapTypePrivate)
{
    MmapType mmapType = (MmapType)0;
    MOCKER(ReadCmdlineByPid).stubs().will(invoke(MockReadCmdlinePrivate));
    int ret = ParseMmapType(1, &mmapType);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(MMAP_PARIVATE, mmapType);
}

TEST_F(ManageTest, TestParseMmapTypeShared)
{
    MmapType mmapType = (MmapType)0;
    MOCKER(ReadCmdlineByPid).stubs().will(invoke(MockReadCmdlineShared));
    int ret = ParseMmapType(1, &mmapType);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(MMAP_SHARED, mmapType);
}

extern "C" int VMPreprocess(pid_t pid, ProcessAttr *attr);
TEST_F(ManageTest, TestVMProcessNormal)
{
    pid_t pid = 1;
    ProcessAttr attr = {};
    int ret;

    /* 非 VM_TYPE，直接返回 0 */
    ret = VMPreprocess(pid, &attr);
    EXPECT_EQ(0, ret);

    GlobalMockObject::verify();
    /* VM_TYPE，ParseMmapType 成功 */
    attr.type = VM_TYPE;
    MOCKER(ParseMmapType).stubs().will(returnValue(0));
    ret = VMPreprocess(pid, &attr);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestVMProcessParseMmapTypeFailed)
{
    pid_t pid = 1;
    ProcessAttr attr = {};

    /* VM_TYPE 但 ParseMmapType 失败，仍返回 0（保守策略） */
    attr.type = VM_TYPE;
    MOCKER(ParseMmapType).stubs().will(returnValue(-EINVAL));

    int ret = VMPreprocess(pid, &attr);
    EXPECT_EQ(0, ret);
}

extern "C" int SetProcessConfig(ProcessAttr *attr, ProcessParam *param, bool skipRemoteResidencyCheck);
TEST_F(ManageTest, TestSetProcessConfig)
{
    g_processManager.nrLocalNuma = 4;
    ProcessAttr attr = {};
    attr.state = PROC_IDLE;
    ProcessParam param = {
        .pid = 1,
        .count = 1,
    };
    param.numaParam[0].nid = 4;
    param.numaParam[0].ratio = 50;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    /* 位图须在 InitProcessAttrArrays 分配后设置：预置本地过渡位（模拟纳管时的观测值），
     * 配置事件（SetProcessConfig）只叠加远端 L2 位，不重写本地位 */
    NumaBitmapSet(&attr.numaAttr.numaNodes, 0);
    MOCKER(SetLocalNumaByCpu).expects(once()).will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddEmptyCandidateResidentForTest));
    int ret = SetProcessConfig(&attr, &param, false);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(attr.pid, 1);
    EXPECT_EQ(1U, attr.targetConfig.count);
    EXPECT_EQ(4, attr.targetConfig.targets[0].remoteNid);
    EXPECT_EQ(NM_AT(attr.strategyAttr.initRemoteMemRatio, 0, 4), 50);
    EXPECT_EQ(attr.numaAttr.numaNodes.bits[0], 17UL);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestSetProcessConfigTracksUnexpectedRemoteResidencyForDrain)
{
    g_processManager.nrLocalNuma = 4;
    ProcessAttr attr = {};
    attr.state = PROC_IDLE;
    ProcessParam param = {
        .pid = 1,
        .count = 1,
    };
    param.numaParam[0].nid = 4;
    param.numaParam[0].ratio = 50;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NumaBitmapSet(&attr.numaAttr.numaNodes, 0);
    MOCKER(SetLocalNumaByCpu).expects(once()).will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddUnexpectedRemoteResidentForTest));
    int ret = SetProcessConfig(&attr, &param, false);
    EXPECT_EQ(0, ret);
    EXPECT_TRUE(InAttrL2(&attr, 5));
    EXPECT_EQ(nullptr, FindProcessRemoteTarget(&attr.targetConfig, 5));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestSetProcessConfigSkipsUnexpectedRemoteResidencyWhenStatScan)
{
    g_processManager.nrLocalNuma = 4;
    ProcessAttr attr = {};
    attr.state = PROC_IDLE;
    ProcessParam param = {
        .pid = 1,
        .count = 1,
    };
    param.numaParam[0].nid = 4;
    param.numaParam[0].ratio = 50;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NumaBitmapSet(&attr.numaAttr.numaNodes, 0);
    MOCKER(SetLocalNumaByCpu).expects(once()).will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddUnexpectedRemoteResidentForTest));
    int ret = SetProcessConfig(&attr, &param, true);
    EXPECT_EQ(0, ret);
    EXPECT_FALSE(InAttrL2(&attr, 5));
    FreeProcessAttrArrays(&attr);
}

extern "C" FILE *OpenNumaMaps(pid_t pid);
TEST_F(ManageTest, TestOpenNumaMaps)
{
    int pid = 1;
    MOCKER(fopen).stubs().will(returnValue(reinterpret_cast<FILE *>(0x1234)));

    FILE *ret = OpenNumaMaps(pid);
    EXPECT_NE(ret, nullptr);
}

extern "C" int GetPidNumaPagesFromNumaMaps(pid_t pid, uint64_t numaPages[SMAP_MAX_NUMNODES], bool onlyHuge);
TEST_F(ManageTest, TestGetPidNumaPagesFromNumaMapsOpenFailure)
{
    uint64_t numaPages[SMAP_MAX_NUMNODES] = {0};
    MOCKER(OpenNumaMaps).expects(once()).will(returnValue(static_cast<FILE *>(nullptr)));
    int ret = GetPidNumaPagesFromNumaMaps(1234, numaPages, false);
    EXPECT_EQ(-EINVAL, ret);
}

extern "C" bool IsNumaMapLineHuge(char *line);
TEST_F(ManageTest, TestIsNumaMapLineHuge)
{
    char line[] = "abcdesgsasdfskernelpagesize_kB=2048";
    bool ret = IsNumaMapLineHuge(line);
    EXPECT_EQ(ret, true);
}

extern "C" int IsPidUsingHugePages(pid_t pid);

TEST_F(ManageTest, TestIsPidUsingHugePagesOpenFailure)
{
    /* numa_maps 不可读时，迁出接口将该 PID 视为无效并跳过 */
    errno = EACCES;
    MOCKER(OpenNumaMaps).expects(once()).will(returnValue((FILE *)nullptr));
    int ret = IsPidUsingHugePages(1234);
    EXPECT_EQ(-ESRCH, ret);
}

TEST_F(ManageTest, TestIsPidUsingHugePagesPidNotExist)
{
    /* 真实路径：pid 不存在时 /proc/<pid>/numa_maps 打开返回 ENOENT，应返回 -ESRCH */
    pid_t notExistPid = (pid_t)0x7fffffff;
    int ret = IsPidUsingHugePages(notExistPid);
    EXPECT_EQ(-ESRCH, ret);
}

TEST_F(ManageTest, TestIsPidUsingHugePagesZombieProcess)
{
    /* 僵尸进程（退出后未被回收）：/proc/<pid> 节点仍在但 mm 已释放，
     * 内核 open numa_maps 返回 ESRCH 而非 ENOENT，同样应按"进程不存在"返回 -ESRCH */
    errno = ESRCH;
    MOCKER(OpenNumaMaps).expects(once()).will(returnValue((FILE *)nullptr));
    int ret = IsPidUsingHugePages(1234);
    EXPECT_EQ(-ESRCH, ret);
}

TEST_F(ManageTest, TestIsPidUsingHugePagesHasHuge)
{
    /* Use fmemopen to create a real FILE* from a memory buffer so fgets works naturally */
    const char *huge_data = "00100000 N0=1 N2=3 kernelpagesize_kB=2048\n";
    FILE *fp = fmemopen((void *)huge_data, strlen(huge_data), "r");
    ASSERT_NE(nullptr, fp);
    MOCKER(OpenNumaMaps).stubs().will(returnValue(fp));
    /* IsPidUsingHugePages 内部 fclose(fp) 真实关闭 fmemopen 流，此处不再重复 fclose */
    bool ret = IsPidUsingHugePages(1234);
    EXPECT_EQ(true, ret);
}

TEST_F(ManageTest, TestIsPidUsingHugePagesNoHuge)
{
    const char *no_huge_data = "00100000 N0=1 N2=3 kernelpagesize_kB=4\n";
    /* 读取结束复查会再次调用 OpenNumaMaps，需提供第二个独立流避免重复 fclose 同一流 */
    FILE *fp = fmemopen((void *)no_huge_data, strlen(no_huge_data), "r");
    FILE *fpAgain = fmemopen((void *)no_huge_data, strlen(no_huge_data), "r");
    ASSERT_NE(nullptr, fp);
    ASSERT_NE(nullptr, fpAgain);
    MOCKER(OpenNumaMaps).stubs().will(returnValue(fp)).then(returnValue(fpAgain));
    /* 复查时重新打开成功（进程仍存活），保持 false 语义 */
    bool ret = IsPidUsingHugePages(1234);
    EXPECT_EQ(false, ret);
}

TEST_F(ManageTest, TestIsPidUsingHugePagesMidReadExit)
{
    /* 读取结束未发现大页且重新打开失败：进程读取期间退出（含僵尸态），返回 -ESRCH */
    const char *no_huge_data = "00100000 N0=1 N2=3 kernelpagesize_kB=4\n";
    FILE *fp = fmemopen((void *)no_huge_data, strlen(no_huge_data), "r");
    ASSERT_NE(nullptr, fp);
    MOCKER(OpenNumaMaps).stubs().will(returnValue(fp)).then(returnValue(static_cast<FILE *>(nullptr)));
    int ret = IsPidUsingHugePages(1234);
    EXPECT_EQ(-ESRCH, ret);
}

extern "C" void SetLocalByNumaMaps(char *line, uint32_t *nodeBitmap, bool hugeFlag);
TEST_F(ManageTest, TestSetLocalByNumaMaps)
{
    char line[] = "00100000 N0=1 N2=3 kernelpagesize_kB=2048";
    uint32_t nodeBitmap = 0;
    SetLocalByNumaMaps(line, &nodeBitmap, true);
    EXPECT_EQ(nodeBitmap, BIT(0) | BIT(2));
}

extern "C" int SetProcessLocalNuma(pid_t pid, NumaBitmap *nodeBitmap, bool hugeFlag);
extern "C" int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t *mask);
TEST_F(ManageTest, TestSetProcessLocalNuma)
{
    int pid = 1;
    NumaBitmap nodeBitmap = {};
    (void)NumaBitmapAlloc(&nodeBitmap);
    g_processManager.nrLocalNuma = 4;
    CPU_ZERO(&g_fake_cpu_mask);
    CPU_SET(1, &g_fake_cpu_mask);
    CPU_SET(2, &g_fake_cpu_mask);
    MOCKER(sched_getaffinity).stubs().will(invoke(fake_sched_getaffinity));
    MOCKER(GetNodeFromCpu).stubs().will(returnValue(1)).then(returnValue(2));
    int ret = SetProcessLocalNuma(pid, &nodeBitmap, true);
    EXPECT_EQ(ret, 0);
    /* Observed local nodes (affinity ∪ numa_maps), not the full local set. */
    EXPECT_EQ(BIT(1) | BIT(2), nodeBitmap.bits[0]);
}

static int AddAffinityLocalForTest(pid_t pid, uint32_t *nodeBitmap)
{
    (void)pid;
    *nodeBitmap |= BIT(0);
    return 0;
}

static int AddCandidateResidentForTest(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                       uint64_t numaPages[SMAP_MAX_NUMNODES])
{
    (void)pid;
    EXPECT_FALSE(hugeFlag);
    *residentLocalMask |= BIT(2);
    numaPages[2] = 10;
    return 0;
}

static int AddEmptyCandidateResidentForTest(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                            uint64_t numaPages[SMAP_MAX_NUMNODES])
{
    (void)pid;
    (void)hugeFlag;
    (void)residentLocalMask;
    (void)numaPages;
    return 0;
}

static int RestagePendingDuringObservation(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                           uint64_t numaPages[SMAP_MAX_NUMNODES])
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_MEMSIZE_MODE;
    config.count = 1;
    config.targets[0] = {6, 0, 8192};
    EXPECT_EQ(0, StagePendingMigrationTargets(g_restagedAttr, &config, false));
    return AddEmptyCandidateResidentForTest(pid, hugeFlag, residentLocalMask, numaPages);
}

static int AddUnexpectedRemoteResidentForTest(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                              uint64_t numaPages[SMAP_MAX_NUMNODES])
{
    (void)pid;
    (void)hugeFlag;
    *residentLocalMask |= BIT(0);
    numaPages[0] = 10;
    numaPages[5] = 1;
    return 0;
}

static int AddPairRemoteResidentForTest(pid_t pid, bool hugeFlag, uint32_t *residentLocalMask,
                                        uint64_t numaPages[SMAP_MAX_NUMNODES])
{
    (void)pid;
    (void)hugeFlag;
    *residentLocalMask |= BIT(0) | BIT(1);
    numaPages[0] = 61866;
    numaPages[1] = 10564;
    numaPages[3] = 36174;
    numaPages[12] = 36194;
    return 0;
}

static ProcessParam InitCandidateTest(ProcessAttr *active, int nrLocalNuma = 4)
{
    active->pid = 123;
    active->type = PROCESS_TYPE;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, active);
    g_processManager.nrLocalNuma = nrLocalNuma;
    return ProcessParam{
        .pid = active->pid,
        .scanType = NORMAL_SCAN,
        .count = 0,
    };
}

TEST_F(ManageTest, TestSetProcessLocalNumaRejectsUnavailableObservations)
{
    NumaBitmap nodeBitmap = {};
    (void)NumaBitmapAlloc(&nodeBitmap);
    MOCKER(SetLocalNumaByCpu).expects(once()).will(returnValue(-EIO));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(returnValue(-EINVAL));

    EXPECT_EQ(-EIO, SetProcessLocalNuma(123, &nodeBitmap, false));
    EXPECT_EQ(0U, nodeBitmap.bits[0]);
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateSamplesOnce)
{
    ProcessAttr active = {};
    ProcessParam param = InitCandidateTest(&active);
    ASSERT_EQ(0, InitProcessAttrArrays(&active));
    param.ignoreRemoteCapacity = true;
    ProcessManageCandidate candidate = {};

    MOCKER(DetectPidType).expects(once()).will(returnValue(0));
    MOCKER(SetLocalNumaByCpu).expects(once()).will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddCandidateResidentForTest));
    MOCKER(GetPidNumaPagesFromNumaMaps).expects(never());
    MOCKER(SyncAllProcessConfig).expects(once()).will(returnValue(0));

    ASSERT_EQ(0, PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate));
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_EQ(0U, active.managedLocalState.managedLocalMask);
    EXPECT_EQ(BIT(0) | BIT(2), candidate.prepared->managedLocalState.managedLocalMask);
    /* numaAttr.numaNodes is user-synthesized from page-count readback; it stays 0 at prepare time. */
    EXPECT_EQ(0U, candidate.prepared->numaAttr.numaNodes.bits[0]);
    EXPECT_TRUE(candidate.prepared->ignoreRemoteCapacity);

    PublishProcessManageCandidate(&candidate);
    EXPECT_EQ(BIT(0) | BIT(2), active.managedLocalState.managedLocalMask);
    EXPECT_TRUE(active.ignoreRemoteCapacity);
    EXPECT_EQ(nullptr, candidate.prepared);
    FreeProcessAttrArrays(&active);
}

TEST_F(ManageTest, TestPublishProcessManageCandidateStagesCapacityBypass)
{
    ProcessAttr active = {};
    ProcessAttr *prepared = (ProcessAttr *)calloc(1, sizeof(ProcessAttr));
    ASSERT_NE(nullptr, prepared);
    active.pid = 123;
    prepared->pid = active.pid;
    prepared->pendingTargetConfig.migrateMode = MIG_MEMSIZE_MODE;
    prepared->pendingTargetConfig.sourceLocalNid = NUMA_NO_NODE;
    prepared->pendingTargetConfig.count = 1;
    prepared->pendingTargetConfig.targets[0] = {4, 0, 2048};
    prepared->pendingTargetConfigValid = true;
    prepared->pendingIgnoreRemoteCapacity = true;
    ProcessManageCandidate candidate = {
        .active = &active,
        .prepared = prepared,
        .isPending = true,
    };

    MOCKER(SyncAllProcessConfig).expects(once()).will(returnValue(0));

    PublishProcessManageCandidate(&candidate);
    EXPECT_TRUE(active.pendingTargetConfigValid);
    EXPECT_TRUE(active.pendingIgnoreRemoteCapacity);
    EXPECT_EQ(4, active.pendingTargetConfig.targets[0].remoteNid);
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateAffinityFailureUsesResident)
{
    ProcessAttr active = {};
    ProcessParam param = InitCandidateTest(&active);
    ProcessManageCandidate candidate = {};
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&active));

    MOCKER(DetectPidType).expects(once()).will(returnValue(0));
    MOCKER(SetLocalNumaByCpu).expects(once()).will(returnValue(-EIO));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddCandidateResidentForTest));

    ASSERT_EQ(0, PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate));
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_EQ(BIT(2), candidate.prepared->managedLocalState.managedLocalMask);
    /* numaAttr.numaNodes is user-synthesized from page-count readback; it stays 0 at prepare time. */
    EXPECT_EQ(0U, candidate.prepared->numaAttr.numaNodes.bits[0]);
    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateResidentFailureUsesAffinity)
{
    ProcessAttr active = {};
    ProcessParam param = InitCandidateTest(&active);
    ProcessManageCandidate candidate = {};
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&active));

    MOCKER(DetectPidType).expects(once()).will(returnValue(0));
    MOCKER(SetLocalNumaByCpu).expects(once()).will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(returnValue(-EIO));

    ASSERT_EQ(0, PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate));
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_EQ(BIT(0), candidate.prepared->managedLocalState.managedLocalMask);
    /* numaAttr.numaNodes is user-synthesized from page-count readback; it stays 0 at prepare time. */
    EXPECT_EQ(0U, candidate.prepared->numaAttr.numaNodes.bits[0]);
    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateEmptyObservationUsesAllLocal)
{
    ProcessAttr active = {};
    ProcessParam param = InitCandidateTest(&active, 3);
    ASSERT_EQ(0, InitProcessAttrArrays(&active));
    ProcessManageCandidate candidate = {};

    MOCKER(DetectPidType).expects(once()).will(returnValue(0));
    MOCKER(SetLocalNumaByCpu).expects(once()).will(returnValue(0));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddEmptyCandidateResidentForTest));

    ASSERT_EQ(0, PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate));
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_EQ(0x7U, candidate.prepared->managedLocalState.managedLocalMask);
    /* numaAttr.numaNodes is user-synthesized from page-count readback; it stays 0 at prepare time. */
    EXPECT_EQ(0U, candidate.prepared->numaAttr.numaNodes.bits[0]);
    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateSeedsLocalNumaNodes)
{
    /* New pid: not registered in slots, so the prepare path takes the new-process branch. */
    ProcessParam param = {
        .pid = 456,
        .scanType = NORMAL_SCAN,
        .count = 0,
    };
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nrLocalNuma = 4;
    ProcessManageCandidate candidate = {};

    MOCKER(DetectPidType).stubs().will(returnValue(0));
    MOCKER(SetLocalNumaByCpu).stubs().will(returnValue(0));
    MOCKER(GetProcessNumaMapsObservation).stubs().will(invoke(AddEmptyCandidateResidentForTest));

    ASSERT_EQ(0, PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate));
    ASSERT_NE(nullptr, candidate.prepared);
    /* Local full mask is seeded at add time so GetAttrL1 is valid before the first kernel readback. */
    EXPECT_EQ(0xFU, candidate.prepared->numaAttr.numaNodes.bits[0]);
    DiscardProcessManageCandidate(&candidate);
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateRejectsNoObservation)
{
    ProcessAttr active = {};
    ProcessParam param = InitCandidateTest(&active);
    ASSERT_EQ(0, InitProcessAttrArrays(&active));
    active.numaAttr.numaNodes = BmFromWord(BIT(0));
    ProcessManageCandidate candidate = {};

    MOCKER(DetectPidType).expects(once()).will(returnValue(0));
    MOCKER(SetLocalNumaByCpu).expects(once()).will(returnValue(-EIO));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(returnValue(-EINVAL));

    EXPECT_EQ(-EIO, PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate));
    EXPECT_EQ(nullptr, candidate.prepared);
    EXPECT_EQ(BIT(0), active.numaAttr.numaNodes.bits[0]);
    FreeProcessAttrArrays(&active);
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateTracksUnexpectedRemoteForDrain)
{
    /* 上游设计：驻留在未配置远端节点的页面不再拒绝纳管；
     * 用户态合成 numaNodes 时远端位仅来自 targetConfig，意外远端驻留自然被忽略 */
    ProcessAttr active = {};
    ProcessParam param = InitCandidateTest(&active);
    param.count = 1;
    param.numaParam[0].nid = 4;
    param.numaParam[0].migrateMode = MIG_RATIO_MODE;
    ProcessManageCandidate candidate = {};
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&active));

    MOCKER(DetectPidType).expects(once()).will(returnValue(0));
    MOCKER(SetLocalNumaByCpu).expects(once()).will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddUnexpectedRemoteResidentForTest));

    ASSERT_EQ(0, PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate));
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_TRUE(InAttrL2(candidate.prepared, 5));
    EXPECT_EQ(nullptr, FindProcessRemoteTarget(&candidate.prepared->targetConfig, 5));
    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateKeepsPairAccountFor4KMultiNuma)
{
    ProcessAttr active = {};
    ProcessParam param = InitCandidateTest(&active, 2);
    ASSERT_EQ(0, InitProcessAttrArrays(&active));
    ProcessManageCandidate candidate = {};
    ScopedPageSize normalPageSize(4096);

    active.numaAttr.numaNodes = BmFromWord(BIT(0) | BIT(1) | BIT(3) | BIT(12));
    active.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    NM_AT(active.strategyAttr.remoteNrPagesAfterMigrate, 0, 3) = 36174;
    NM_AT(active.strategyAttr.remoteNrPagesAfterMigrate, 1, 12) = 36194;

    param.count = 2;
    param.numaParam[0] = {3, 0, 0, MIG_RATIO_MODE};
    param.numaParam[1] = {12, 0, 0, MIG_RATIO_MODE};

    MOCKER(DetectPidType).expects(once()).will(returnValue(0));
    MOCKER(SetLocalNumaByCpu).expects(once()).will(returnValue(-EIO));
    MOCKER(GetProcessNumaMapsObservation).expects(once()).will(invoke(AddPairRemoteResidentForTest));

    ASSERT_EQ(0, PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate));
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_EQ(36174U, NM_AT(candidate.prepared->strategyAttr.remoteNrPagesAfterMigrate, 0, 3));
    EXPECT_EQ(0U, NM_AT(candidate.prepared->strategyAttr.remoteNrPagesAfterMigrate, 1, 3));
    EXPECT_EQ(0U, NM_AT(candidate.prepared->strategyAttr.remoteNrPagesAfterMigrate, 0, 12));
    EXPECT_EQ(36194U, NM_AT(candidate.prepared->strategyAttr.remoteNrPagesAfterMigrate, 1, 12));
    EXPECT_EQ(3, candidate.prepared->migrateParam[0].nid);
    EXPECT_EQ(12, candidate.prepared->migrateParam[1].nid);
    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
}

extern "C" int ProcessAddManage(ProcessParam *param);
TEST_F(ManageTest, TestProcessAddManageResetPidConfig)
{
    int ret;
    pid_t pid = 123;
    ProcessAttr mockProcess = {};
    mockProcess.pid = pid;
    mockProcess.duration = 100;
    mockProcess.scanTime = 50;

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &mockProcess);
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&mockProcess));
    mockProcess.numaAttr.numaNodes = BmFromWord(31);
    ProcessParam param = {
        .pid = pid,
        .scanTime = 100,
        .duration = 100,
        .count = 1,
    };
    param.numaParam[0].nid = 5;
    param.numaParam[0].ratio = 50;
    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(DetectPidType).stubs().will(returnValue(0));
    MOCKER(GetProcessAttr).stubs().will(returnValue(&mockProcess));
    MOCKER(SetLocalNumaByCpu).stubs().will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).stubs().will(invoke(AddEmptyCandidateResidentForTest));
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    ret = ProcessAddManage(&param);
    EXPECT_EQ(0, ret);

    mockProcess.numaAttr.numaNodes = BmFromWord(47);
    ret = ProcessAddManage(&param);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(mockProcess.scanTime, PmHeadAttr(&g_processManager)->scanTime);
    EXPECT_EQ(mockProcess.duration, PmHeadAttr(&g_processManager)->duration);
    EXPECT_EQ(50., PmHeadAttr(&g_processManager)->initLocalMemRatio);
    FreeProcessAttrArrays(&mockProcess);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

TEST_F(ManageTest, TestProcessAddManageNewPid)
{
    int ret;
    ProcessParam param = {
        .pid = 123,
        .scanTime = 50,
        .duration = 1,
        .scanType = NORMAL_SCAN,
        .count = 1,
    };
    param.numaParam[0].nid = 4;
    param.numaParam[0].ratio = 50;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nr[VM_TYPE] = 0;
    g_processManager.nrLocalNuma = 4;
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    g_pageSizeHuge = PAGESIZE_2M;
    MOCKER(DetectPidType).stubs().will(returnValue((int)VM_TYPE));
    MOCKER(VMPreprocess).stubs().will(returnValue(0));
    MOCKER(GetPidNrPages).stubs().will(returnValue(0x100));
    MOCKER(EnvMutexLock).stubs().will(ignoreReturnValue());
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    MOCKER(EnvMutexUnlock).stubs().will(ignoreReturnValue());
    MOCKER(SetLocalNumaByCpu).stubs().will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).stubs().will(invoke(AddEmptyCandidateResidentForTest));
    MOCKER(SetProcessLocalNuma).stubs().will(returnValue(0));

    ret = ProcessAddManage(&param);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1, g_processManager.nr[VM_TYPE]);
    EXPECT_NE(nullptr, PmHeadAttr(&g_processManager));
    EXPECT_EQ(DEFAULT_SCAN_PERIOD, PmHeadAttr(&g_processManager)->scanTime); // 首次扫描使用DEFAULT_SCAN_PERIOD
    EXPECT_EQ(param.duration, PmHeadAttr(&g_processManager)->duration);
    EXPECT_EQ(param.scanType == NORMAL_SCAN ? DEFAULT_MIGRATE_PERIOD : 0, PmHeadAttr(&g_processManager)->migPeriod);
    EXPECT_EQ(50, PmHeadAttr(&g_processManager)->initLocalMemRatio);

    // when scanType is HAM_SCAN/STATISTIC_SCAN, state should be set to PROC_MOVE
    free(PmHeadAttr(&g_processManager));
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nr[VM_TYPE] = 0;
    param.scanType = HAM_SCAN;
    MOCKER(DetectPidType).stubs().will(returnValue((int)VM_TYPE));
    MOCKER(SetProcessLocalNuma).stubs().will(returnValue(0));
    ret = ProcessAddManage(&param);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1, g_processManager.nr[VM_TYPE]);
    EXPECT_NE(nullptr, PmHeadAttr(&g_processManager));
    EXPECT_EQ(DEFAULT_SCAN_PERIOD,
              PmHeadAttr(&g_processManager)->scanTime); // 首次扫描使用DEFAULT_SCAN_PERIOD
    EXPECT_EQ(param.duration, PmHeadAttr(&g_processManager)->duration);
    EXPECT_EQ(param.scanType == NORMAL_SCAN ? DEFAULT_MIGRATE_PERIOD : 0, PmHeadAttr(&g_processManager)->migPeriod);
    EXPECT_EQ(50, PmHeadAttr(&g_processManager)->initLocalMemRatio);
    EXPECT_EQ(PROC_MOVE, PmHeadAttr(&g_processManager)->state);
    FreeProcessAttrArrays(PmHeadAttr(&g_processManager));
    free(PmHeadAttr(&g_processManager));
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nr[VM_TYPE] = 0;
}

TEST_F(ManageTest, TestProcessAddManageNewPidFailed)
{
    int ret;
    ProcessParam param = {
        .pid = 123,
        .scanType = NORMAL_SCAN,
        .count = 1,
    };
    param.numaParam[0].nid = 1;
    param.numaParam[0].ratio = 50;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nr[VM_TYPE] = 0;
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    g_pageSizeHuge = PAGESIZE_2M;
    MOCKER(DetectPidType).stubs().will(returnValue((int)VM_TYPE));
    MOCKER(VMPreprocess).stubs().will(returnValue(-EINVAL));
    ret = ProcessAddManage(&param);
    EXPECT_EQ(-EINVAL, ret);
    EXPECT_EQ(0, g_processManager.nr[VM_TYPE]);
}

static void FillPolicyForManageTest(GroupMigrationPolicy *policy)
{
    policy->enabled = true;
    policy->groupCount = 1;
    policy->groups[0].localCount = 1;
    policy->groups[0].locals[0].nid = 0;
    policy->groups[0].locals[0].localReservePages = 2;
    policy->groups[0].targetCount = 1;
    policy->groups[0].targets[0].nid = 4;
    policy->groups[0].targets[0].quotaPages = 8;
    policy->groups[0].targets[0].usedPages = 3;
}

extern "C" int ProcessAddGroupedManage(pid_t pid, const NumaBitmap *nodeBitmap, const GroupMigrationPolicy *policy);
TEST_F(ManageTest, TestProcessAddGroupedManageNewPid)
{
    GroupMigrationPolicy policy = {};
    FillPolicyForManageTest(&policy);

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nr[VM_TYPE] = 0;
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    g_pageSizeHuge = PAGESIZE_2M;
    MOCKER(DetectPidType).stubs().will(returnValue((int)VM_TYPE));
    MOCKER(VMPreprocess).stubs().will(returnValue(0));
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));

    NumaBitmap bm = BmFromWord(0x11);
    int ret = ProcessAddGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(0, ret);
    ASSERT_NE(nullptr, PmHeadAttr(&g_processManager));
    EXPECT_EQ(1, g_processManager.nr[VM_TYPE]);
    EXPECT_EQ(1234, PmHeadAttr(&g_processManager)->pid);
    EXPECT_EQ(0x11UL, PmHeadAttr(&g_processManager)->numaAttr.numaNodes.bits[0]);
    EXPECT_TRUE(PmHeadAttr(&g_processManager)->groupPolicy.enabled);
    EXPECT_EQ((uint64_t)2, PmHeadAttr(&g_processManager)->groupPolicy.groups[0].locals[0].localReservePages);
    EXPECT_EQ((uint64_t)3, PmHeadAttr(&g_processManager)->groupPolicy.groups[0].targets[0].usedPages);

    FreeProcessAttrArrays(PmHeadAttr(&g_processManager));
    free(PmHeadAttr(&g_processManager));
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nr[VM_TYPE] = 0;
}

TEST_F(ManageTest, TestProcessAddGroupedManageUpdateExistingPid)
{
    ProcessAttr current = {};
    GroupMigrationPolicy policy = {};
    FillPolicyForManageTest(&policy);
    policy.groups[0].targets[0].usedPages = 6;

    current.pid = 1234;
    current.next = nullptr;
    current.pendingGroupPolicy.valid = true;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &current);
    MOCKER(DetectPidType).stubs().will(returnValue((int)VM_TYPE));
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));

    NumaBitmap bm = BmFromWord(0x21);
    int ret = ProcessAddGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(1234, current.pid);
    EXPECT_EQ(0x21UL, current.numaAttr.numaNodes.bits[0]);
    EXPECT_TRUE(current.groupPolicy.enabled);
    EXPECT_FALSE(current.pendingGroupPolicy.valid);
    EXPECT_EQ((uint64_t)6, current.groupPolicy.groups[0].targets[0].usedPages);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

TEST_F(ManageTest, TestProcessAddGroupedManageRejectsInvalidInputs)
{
    GroupMigrationPolicy policy = {};
    FillPolicyForManageTest(&policy);

    NumaBitmap bm = BmFromWord(0x11);
    MOCKER(DetectPidType).stubs().will(returnValue(-EINVAL));
    int ret = ProcessAddGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    // DetectPidType returns PROCESS_TYPE (0), which is not VM_TYPE — should be rejected
    MOCKER(DetectPidType).stubs().will(returnValue(0));
    ret = ProcessAddGroupedManage(1234, &bm, nullptr);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    // DetectPidType returns VM_TYPE, but policy is invalid
    policy.enabled = false;
    MOCKER(DetectPidType).stubs().will(returnValue((int)VM_TYPE));
    ret = ProcessAddGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(-EINVAL, ret);
    NumaBitmapFree(&bm);
}

extern "C" int ProcessSetPendingGroupedManage(pid_t pid, const NumaBitmap *nodeBitmap, const GroupMigrationPolicy *policy);
TEST_F(ManageTest, TestProcessSetPendingGroupedManage)
{
    ProcessAttr current = {};
    GroupMigrationPolicy policy = {};
    FillPolicyForManageTest(&policy);

    current.pid = 1234;
    current.state = PROC_MIGRATE;
    current.groupPolicy.enabled = true;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &current);

    NumaBitmap bm = BmFromWord(0x31);
    int ret = ProcessSetPendingGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(0, ret);
    EXPECT_TRUE(current.pendingGroupPolicy.valid);
    EXPECT_EQ((uint32_t)0x31, current.pendingGroupPolicy.nodeBitmap.bits[0]);
    EXPECT_EQ((uint64_t)3, current.pendingGroupPolicy.policy.groups[0].targets[0].usedPages);

    policy.groups[0].targets[0].usedPages = 6;
    NumaBitmapFree(&bm);
    bm = BmFromWord(0x41);
    ret = ProcessSetPendingGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(0, ret);
    EXPECT_EQ((uint32_t)0x41, current.pendingGroupPolicy.nodeBitmap.bits[0]);
    EXPECT_EQ((uint64_t)6, current.pendingGroupPolicy.policy.groups[0].targets[0].usedPages);

    current.state = PROC_IDLE;
    ret = ProcessSetPendingGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(-EINVAL, ret);
    NumaBitmapFree(&bm);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

static int FillPendingGroupedNumaPages(pid_t pid, uint64_t numaPages[SMAP_MAX_NUMNODES], bool onlyHuge)
{
    (void)pid;
    (void)onlyHuge;
    numaPages[4] = 2;
    return 0;
}

extern "C" int ApplyPendingGroupedPolicy(ProcessAttr *attr);
TEST_F(ManageTest, TestApplyPendingGroupedPolicy)
{
    ProcessAttr current = {};
    GroupMigrationPolicy active = {};
    GroupMigrationPolicy pending = {};
    FillPolicyForManageTest(&active);
    FillPolicyForManageTest(&pending);
    pending.groups[0].targets[0].usedPages = 6;
    pending.groups[0].swapCandidateRounds = 3;

    current.pid = 1234;
    current.groupPolicy = active;
    current.pendingGroupPolicy.valid = true;
    current.pendingGroupPolicy.nodeBitmap = BmFromWord(0x31);
    current.pendingGroupPolicy.policy = pending;
    g_processManager.nrLocalNuma = 4;
    /* usedPages 初始化按 g_remoteNids 迭代，需注册远端节点 4 */
    g_remoteNids[0] = 4;
    g_nrRemote = 1;
    MOCKER(GetPidNumaPagesFromNumaMaps).expects(once()).will(invoke(FillPendingGroupedNumaPages));
    MOCKER(AccessIoctlAddPid).expects(once()).will(returnValue(0));
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));

    int ret = ApplyPendingGroupedPolicy(&current);
    EXPECT_EQ(0, ret);
    EXPECT_FALSE(current.pendingGroupPolicy.valid);
    EXPECT_EQ(0x31UL, current.numaAttr.numaNodes.bits[0]);
    EXPECT_EQ((uint64_t)2, current.groupPolicy.groups[0].targets[0].usedPages);
    EXPECT_EQ((uint8_t)0, current.groupPolicy.groups[0].swapCandidateRounds);
    g_nrRemote = 0;
}

TEST_F(ManageTest, TestProcessAddGroupedManageRejectsLimitAndPreprocessFailure)
{
    GroupMigrationPolicy policy = {};
    FillPolicyForManageTest(&policy);

    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nr[VM_TYPE] = MAX_2M_PROCESSES_CNT;
    NumaBitmap bm = BmFromWord(0x11);
    MOCKER(DetectPidType).stubs().will(returnValue((int)VM_TYPE));
    int ret = ProcessAddGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(-EINVAL, ret);

    GlobalMockObject::verify();
    g_processManager.nr[VM_TYPE] = 0;
    MOCKER(DetectPidType).stubs().will(returnValue((int)VM_TYPE));
    MOCKER(VMPreprocess).stubs().will(returnValue(-ENOMEM));
    ret = ProcessAddGroupedManage(1234, &bm, &policy);
    EXPECT_EQ(-ENOMEM, ret);
    NumaBitmapFree(&bm);
    EXPECT_EQ(nullptr, PmHeadAttr(&g_processManager));
    EXPECT_EQ(0, g_processManager.nr[VM_TYPE]);
}

extern "C" void CalcActcStats(ProcessAttr *attr);
extern "C" uint32_t GetRemoteHotThreshold(void);
TEST_F(ManageTest, TestCalcActcStats)
{
    ProcessAttr attr = {};
    ActcData data[3] = {};

    data[0].freq = 0;
    data[1].freq = 3;
    data[1].isWhiteListPage = true;
    data[2].freq = 10;
    attr.scanAttr.actcData[4] = data;
    attr.scanAttr.actcLen[4] = 3;
    /* CalcActcStats 会遍历 selectedBuckets/actCount（堆分配数组），需先初始化 */
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.scanAttr.actCount[1].pageNum = 99;
    MOCKER(GetRemoteHotThreshold).stubs().will(returnValue((uint32_t)5));

    CalcActcStats(&attr);
    EXPECT_EQ((uint64_t)0, attr.scanAttr.actCount[1].pageNum);
    EXPECT_EQ((uint64_t)3, attr.scanAttr.actCount[4].pageNum);
    EXPECT_EQ((uint8_t)10, attr.scanAttr.actCount[4].freqMax);
    EXPECT_EQ((uint8_t)0, attr.scanAttr.actCount[4].freqMin);
    EXPECT_EQ((uint64_t)2, attr.scanAttr.actCount[4].freqNum);
    EXPECT_EQ((uint64_t)13, attr.scanAttr.actCount[4].freqSum);
    EXPECT_EQ((uint32_t)1, attr.scanAttr.actCount[4].freqZero);
    EXPECT_EQ((uint64_t)1, attr.scanAttr.actCount[4].remoteHotNum);
    EXPECT_EQ((uint64_t)1, attr.scanAttr.actCount[4].whiteNum);
    FreeProcessAttrArrays(&attr);
}

extern "C" void ClearProcessActcData(ProcessAttr *attr);
TEST_F(ManageTest, TestClearProcessActcData)
{
    ProcessAttr attr = {};
    ActcData *buf = (ActcData *)malloc(sizeof(ActcData) * 4);
    ASSERT_NE(nullptr, buf);
    attr.scanAttr.actcData[0] = buf;
    attr.scanAttr.actcData[1] = buf + 2;
    attr.scanAttr.actcLen[0] = 2;
    attr.scanAttr.actcLen[1] = 2;

    ClearProcessActcData(&attr);
    // actcLen 清零、缓冲释放且各 nid 指针复位
    for (int nid = 0; nid < SMAP_MAX_NUMNODES; nid++) {
        EXPECT_EQ((uint64_t)0, attr.scanAttr.actcLen[nid]);
        EXPECT_EQ(nullptr, attr.scanAttr.actcData[nid]);
    }

    // 二次调用（无数据）：no-op 不崩溃
    ClearProcessActcData(&attr);
    ClearProcessActcData(nullptr);
}

extern "C" void PidSlotInit(struct ProcessManager *manager);
extern "C" void PidSlotDestroy(struct ProcessManager *manager);

/*
 * 以下用例不依赖 mockcpp 打桩，直接走真实 FreqWaiter 回调机制验证
 * freq_query 等待语义：超时取消、回调唤醒拷贝、无数据 -EINVAL。
 * SetUp 的 memset 会清掉锁，故每个用例先用 PidSlotInit 重建有效状态。
 */
TEST_F(ManageTest, TestFreqWaiterTimeout)
{
    PidSlotInit(&g_processManager);
    ProcessAttr attr = {.pid = 200};
    attr.scanType = NORMAL_SCAN;
    ASSERT_EQ(0, PidSlotAdd(&g_processManager, &attr));
    /* 注册后不 InvokeFreqCallbacks，CancelFreqWaiter 摘除（返回 false=未被处理） */
    struct FreqWaiter w = {.bufLen = 4, .retCode = -ETIMEDOUT};
    sem_init(&w.sem, 0, 0);
    RegisterFreqWaiter(&attr, &w);
    EXPECT_FALSE(CancelFreqWaiter(&attr, &w));
    sem_destroy(&w.sem);
    PidSlotDestroy(&g_processManager);
}

/* 模拟 scan worker 线程：延迟后预填 actcData + InvokeFreqCallbacks */
static void *FillAndInvokeThread(void *arg)
{
    ProcessAttr *attr = (ProcessAttr *)arg;
    usleep(50000); /* 50ms 后填充，模拟 BuildPidData 完成 */
    ActcData buf[2] = {{.freq = 7}, {.freq = 9}};
    attr->scanAttr.actcData[0] = buf;
    attr->scanAttr.actcLen[0] = 2;
    InvokeFreqCallbacks(attr);
    attr->scanAttr.actcData[0] = nullptr; /* 防止栈变量悬挂 */
    attr->scanAttr.actcLen[0] = 0;
    return nullptr;
}

TEST_F(ManageTest, TestFreqWaiterCallbackWakeup)
{
    PidSlotInit(&g_processManager);
    ProcessAttr attr = {.pid = 202};
    attr.scanType = NORMAL_SCAN;
    ASSERT_EQ(0, PidSlotAdd(&g_processManager, &attr));
    /* 注册 waiter → 子线程延迟 InvokeFreqCallbacks copy+post → 主线程 sem 唤醒读数据 */
    uint16_t data[4] = {0};
    struct FreqWaiter w = {.buf = data, .bufLen = 4, .retCode = -ETIMEDOUT};
    sem_init(&w.sem, 0, 0);
    RegisterFreqWaiter(&attr, &w);
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, nullptr, FillAndInvokeThread, &attr));
    struct timespec ts;
    ts.tv_sec = time(NULL) + 2;
    ts.tv_nsec = 0;
    int r = sem_timedwait(&w.sem, &ts);
    pthread_join(tid, nullptr);
    EXPECT_EQ(0, r);
    EXPECT_EQ(0, w.retCode);
    EXPECT_EQ(2U, w.outLen);
    EXPECT_EQ(7, data[0]);
    EXPECT_EQ(9, data[1]);
    sem_destroy(&w.sem);
    PidSlotDestroy(&g_processManager);
}

TEST_F(ManageTest, TestFreqWaiterInvokeNoData)
{
    PidSlotInit(&g_processManager);
    ProcessAttr attr = {.pid = 203};
    attr.scanType = NORMAL_SCAN;
    ASSERT_EQ(0, PidSlotAdd(&g_processManager, &attr));
    /* actcData 为空时 InvokeFreqCallbacks 应设 outLen=0, retCode=-EINVAL */
    uint16_t data[4] = {0};
    struct FreqWaiter w = {.buf = data, .bufLen = 4, .retCode = -ETIMEDOUT};
    sem_init(&w.sem, 0, 0);
    RegisterFreqWaiter(&attr, &w);
    InvokeFreqCallbacks(&attr); /* actcLen=0 → copy 0 → -EINVAL */
    EXPECT_EQ(0, sem_trywait(&w.sem)); /* InvokeFreqCallbacks 已 post */
    EXPECT_EQ(-EINVAL, w.retCode);
    EXPECT_EQ(0U, w.outLen);
    sem_destroy(&w.sem);
    PidSlotDestroy(&g_processManager);
}

TEST_F(ManageTest, TestFreqWaiterNullAttr)
{
    PidSlotInit(&g_processManager);
    struct FreqWaiter w = {};
    RegisterFreqWaiter(nullptr, &w); /* no crash, returns -EINVAL */
    EXPECT_FALSE(CancelFreqWaiter(nullptr, &w));
    InvokeFreqCallbacks(nullptr); /* no crash */
    PidSlotDestroy(&g_processManager);
}

extern "C" void DistributeActcData(ProcessAttr *attr, struct ProcessMemBitmap *pmb, ActcData *buf);
TEST_F(ManageTest, TestDistributeActcData)
{
    ProcessAttr attr = {};
    struct ProcessMemBitmap pmb = {};
    ActcData buf[3] = {};

    // 填充源数据
    buf[0].freq = 1;
    buf[1].freq = 2;
    buf[2].freq = 3;

    // 模拟上一轮分配的连续缓冲（actcData[0] 指向起始）
    ActcData *oldBuf = (ActcData *)malloc(sizeof(ActcData) * 2);
    ASSERT_NE(nullptr, oldBuf);
    attr.scanAttr.actcData[0] = oldBuf;
    attr.scanAttr.actcData[1] = nullptr;
    attr.scanAttr.actcData[2] = oldBuf + 1;
    pmb.nrPages[0] = 2;
    pmb.nrPages[2] = 1;

    DistributeActcData(&attr, &pmb, buf);
    // 偏移指针分配：actcData[nid] 指向 buf 内偏移位置
    EXPECT_EQ(&buf[0], attr.scanAttr.actcData[0]);
    EXPECT_EQ(nullptr, attr.scanAttr.actcData[1]);
    EXPECT_EQ(&buf[2], attr.scanAttr.actcData[2]);
    EXPECT_EQ((uint64_t)2, attr.scanAttr.actcLen[0]);
    EXPECT_EQ((uint64_t)1, attr.scanAttr.actcLen[2]);
}

TEST_F(ManageTest, TestDistributeActcDataNullBuf)
{
    ProcessAttr attr = {};
    struct ProcessMemBitmap pmb = {}; // 所有 nrPages=0

    // 模拟上一轮有连续缓冲（第一个非空即缓冲区起始）
    ActcData *oldBuf = (ActcData *)malloc(sizeof(ActcData) * 3);
    ASSERT_NE(nullptr, oldBuf);
    attr.scanAttr.actcData[0] = oldBuf;
    attr.scanAttr.actcData[1] = nullptr;
    attr.scanAttr.actcData[2] = oldBuf + 2;
    attr.scanAttr.actcLen[0] = 2;
    attr.scanAttr.actcLen[2] = 1;

    // 所有 nrPages=0：ResetActcData 应释放第一个非空指针，并将所有 actcData 置空
    DistributeActcData(&attr, &pmb, nullptr);
    for (int nid = 0; nid < SMAP_MAX_NUMNODES; nid++) {
        EXPECT_EQ(nullptr, attr.scanAttr.actcData[nid]);
    }
}

TEST_F(ManageTest, TestCheckAndRemoveInvalidProcess)
{
    ProcessAttr attr = {.pid = 1025};
    attr.type = VM_TYPE;
    EnvMutexInit(&g_processManager.threadLock);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    g_processManager.nr[VM_TYPE] = 2;
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    g_pageSizeHuge = PAGESIZE_2M;
    MOCKER(PidIsValid).stubs().will(returnValue(false));
    MOCKER(AccessIoctlRemovePid).expects(once()).will(returnValue(0));
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    MOCKER(FreeProceccesAttr).stubs().will(ignoreReturnValue());
    CheckAndRemoveInvalidProcess();
    EXPECT_EQ(1, g_processManager.nr[VM_TYPE]);
}

TEST_F(ManageTest, TestCheckAndRemoveInvalidProcessTwo)
{
    EnvMutexInit(&g_processManager.threadLock);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    CheckAndRemoveInvalidProcess();
    EXPECT_EQ(0, g_processManager.remoteNumaInfo.usedInfo[0].used);
}

extern "C" void CalRemoteMemUsed(void);
TEST_F(ManageTest, TestCalRemoteMemUsed)
{
    ProcessAttr attr;
    attr.next = nullptr;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    g_processManager.nrLocalNuma = 4;
    PmHeadAttr(&g_processManager)->walkPage.nrPages[4] = 1;
    CalRemoteMemUsed();
    EXPECT_EQ(1, g_processManager.remoteNumaInfo.usedInfo[4].used);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

extern "C" void RemoveManagedProcess(int nr, pid_t *pidArr);
extern "C" struct ProcessManager g_processManager;
TEST_F(ManageTest, TestRemoveManagedProcessInvalidPid)
{
    pid_t pid = 123;
    ProcessAttr mockProcess;
    mockProcess.pid = pid;
    mockProcess.type = PROCESS_TYPE;
    mockProcess.next = nullptr;

    mockProcess.pid = pid;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &mockProcess);
    g_processManager.nr[PROCESS_TYPE] = 1;
    pid_t pidArr[1] = {1};

    RemoveManagedProcess(1, pidArr);
    EXPECT_EQ(1, g_processManager.nr[PROCESS_TYPE]);
}

TEST_F(ManageTest, TestRemoveManagedProcessValidPid)
{
    pid_t pid = 123;
    ProcessAttr mockProcess;
    mockProcess.pid = pid;
    mockProcess.next = nullptr;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &mockProcess);
    pid_t pidArr[1] = {pid};
    int ret;

    mockProcess.type = VM_TYPE;
    g_processManager.nr[VM_TYPE] = 1;
    MOCKER(FreeProceccesAttr).stubs().will(ignoreReturnValue());
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    RemoveManagedProcess(1, pidArr);
    EXPECT_EQ(0, g_processManager.nr[VM_TYPE]);
    EXPECT_EQ(PmHeadAttr(&g_processManager), nullptr);

    GlobalMockObject::verify();
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &mockProcess);
    mockProcess.type = PROCESS_TYPE;
    g_processManager.nr[PROCESS_TYPE] = 1;
    MOCKER(FreeProceccesAttr).stubs().will(ignoreReturnValue());
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    RemoveManagedProcess(1, pidArr);
    EXPECT_EQ(0, g_processManager.nr[PROCESS_TYPE]);
    EXPECT_EQ(PmHeadAttr(&g_processManager), nullptr);
}

extern "C" void RemoveAllManagedProcess(void);
TEST_F(ManageTest, TestRemoveAllManagedProcess)
{
    int ret;

    pid_t pid = 123;

    EnvMutexInit(&g_processManager.threadLock);

    ProcessAttr *mockProcess = (ProcessAttr *)malloc(sizeof(ProcessAttr));
    mockProcess->pid = pid;
    mockProcess->next = nullptr;

    MOCKER(AccessIoctlRemoveAllPid).stubs().will(returnValue(0));
    MOCKER(FreeProceccesAttr).stubs().will(ignoreReturnValue());
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, mockProcess);
    RemoveAllManagedProcess();
    EXPECT_EQ(PmHeadAttr(&g_processManager), nullptr);
    EXPECT_EQ(g_processManager.nr[VM_TYPE], 0);
    EXPECT_EQ(g_processManager.nr[PROCESS_TYPE], 0);

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    RemoveAllManagedProcess();
    EXPECT_EQ(PmHeadAttr(&g_processManager), nullptr);
    EXPECT_EQ(g_processManager.nr[VM_TYPE], 0);
    EXPECT_EQ(g_processManager.nr[PROCESS_TYPE], 0);
}

extern "C" int DestroyProcessManager();
TEST_F(ManageTest, TestDestroyProcessManager)
{
    int ret;
    MOCKER(memset_s).stubs().will(ignoreReturnValue());
    ret = DestroyProcessManager();
    EXPECT_EQ(0, ret);
}

extern "C" struct ProcessManager *GetProcessManager(void);
TEST_F(ManageTest, TestGetProcessManager)
{
    struct ProcessManager *ret = GetProcessManager();
    EXPECT_EQ(&g_processManager, ret);
}

extern "C" void ResetActcData(ActcData *actcData[], int len);
TEST_F(ManageTest, TestResetActcData)
{
    int len = 10;
    ActcData **data = (ActcData **)calloc(len, sizeof(ActcData *));
    ASSERT_NE(nullptr, data);
    // 模拟连续缓冲区设计：actcData[0] 指向缓冲区起始，actcData[2] 指向偏移位置
    ActcData *buf = (ActcData *)malloc(sizeof(ActcData) * 3);
    ASSERT_NE(nullptr, buf);
    data[0] = buf;
    data[2] = buf + 2;

    ResetActcData(data, len);
    // 释放第一个非空指针后，所有指针应为 nullptr
    for (int i = 0; i < len; i++) {
        EXPECT_EQ(nullptr, data[i]);
    }
    free(data);
}

TEST_F(ManageTest, TestResetActcDataAllNull)
{
    int len = 10;
    ActcData **data = (ActcData **)calloc(len, sizeof(ActcData *));
    ASSERT_NE(nullptr, data);
    // 全部为 NULL，ResetActcData 不应 free 任何指针
    ResetActcData(data, len);
    for (int i = 0; i < len; i++) {
        EXPECT_EQ(nullptr, data[i]);
    }
    free(data);
}

extern "C" errno_t memcpy_s(void *dest, size_t numberOfElements, const void *src, size_t count);

TEST_F(ManageTest, TestFreeProceccesAttr)
{
    ProcessAttr *attr = nullptr;

    MOCKER(ResetActcData).expects(never());
    FreeProceccesAttr(attr);
    GlobalMockObject::verify();

    attr = (ProcessAttr *)malloc(sizeof(*attr));
    ASSERT_NE(nullptr, attr);
    MOCKER(ResetActcData).stubs().will(ignoreReturnValue());
    FreeProceccesAttr(attr);
}

extern "C" unsigned long ProcessSmapsFile(pid_t pid, const char *targetLinePrefix, size_t prefixLength, size_t divisor);
TEST_F(ManageTest, TestProcessSmapsFile)
{
    int pid = 1234;
    char targetLinePrefix[] = "test";
    size_t prefixLength = 0;
    size_t divisor = 1;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(-1))
        .then(returnValue(0));
    unsigned long ret = ProcessSmapsFile(pid, targetLinePrefix, prefixLength, divisor);
    EXPECT_EQ(ret, 0);
    static FILE fake_file;
    MOCKER(fopen).stubs().will(returnValue(&fake_file));
    char buf[] = "1";
    MOCKER(fgets).stubs().will(returnValue(&buf[0])).then(returnValue((static_cast<char *>(nullptr))));
    MOCKER(fclose).stubs().will(returnValue(1));
    MOCKER((int (*)(char const *, char const *, void *))sscanf_s).stubs().will(returnValue(0));
    ret = ProcessSmapsFile(pid, targetLinePrefix, prefixLength, divisor);
    EXPECT_EQ(ret, 0);
}

extern "C" unsigned long GetNormalPageCount(pid_t pid);
TEST_F(ManageTest, TestGetNormalPageCount)
{
    int pid = 1234;
    unsigned long ret = GetNormalPageCount(pid);
    EXPECT_EQ(ret, 0);
}

extern "C" unsigned long GetHugePageCount(pid_t pid);
TEST_F(ManageTest, TestGetHugePageCount)
{
    int pid = 1234;
    unsigned long ret = GetHugePageCount(pid);
    EXPECT_EQ(ret, 0);
}

extern "C" unsigned long GetPidNrPages(pid_t pid);
TEST_F(ManageTest, TestGetPidNrPages)
{
    int pid = 1234;
    unsigned long ret = GetPidNrPages(pid);
    EXPECT_EQ(ret, 0);
}

extern "C" int GetNodeFromCpu(int cpu);
TEST_F(ManageTest, TestGetNodeFromCpu)
{
    int cpu = 1234;
    int ret = GetNodeFromCpu(cpu);
    EXPECT_EQ(ret, -EINVAL);
    MOCKER(access).stubs().will(returnValue(0));
    ret = GetNodeFromCpu(cpu);
    EXPECT_EQ(ret, 0);
}

#ifdef CPU_ISSET
#undef CPU_ISSET
#endif
#define CPU_ISSET(x, y) ((x) == 0 ? 1 : 0)
TEST_F(ManageTest, TestGetNumaNodesForPid)
{
    int pid = 1234;
    int node = 0;
    MOCKER(sched_getaffinity).stubs().will(returnValue(-1)).then(returnValue(0));
    MOCKER(access).stubs().will(returnValue(-1)).then(returnValue(0));
    int ret = GetNumaNodesForPid(pid, &node);
    EXPECT_EQ(ret, -EINVAL);
    ret = GetNumaNodesForPid(pid, &node);
    EXPECT_EQ(ret, 0);
}

extern "C" bool IsHugeAligned(uint64_t addr);
TEST_F(ManageTest, TestIsHugeAligned)
{
    uint64_t addr = 0;
    bool ret = IsHugeAligned(addr);
    EXPECT_EQ(ret, true);
}

TEST_F(ManageTest, TestIsHugePageRange)
{
    const char *line = "hugepage";
    int ret = IsHugePageRange(line);
    EXPECT_EQ(ret, 1);
}

extern "C" ssize_t read(int fd, void *buf, size_t count);

extern "C" int open(const char *pathname, int flags);

extern "C" void SetPidNrPages(ProcessAttr *attr, size_t *nrPages, int len);
TEST_F(ManageTest, TestSetPidNrPages)
{
    ProcessAttr *attr = (ProcessAttr *)malloc(sizeof(ProcessAttr));
    size_t *nrPages = (size_t *)malloc(sizeof(size_t) * 2);
    nrPages[0] = 1;
    nrPages[1] = 1;
    SetPidNrPages(attr, nrPages, 2);
    EXPECT_EQ(1, attr->walkPage.nrPages[0]);
    EXPECT_EQ(1, attr->walkPage.nrPages[1]);
    EXPECT_EQ(2, attr->walkPage.nrPage);
    free(attr);
    free(nrPages);
}

extern "C" void ClearRemoteMemUsed();
TEST_F(ManageTest, TestClearRemoteMemUsed)
{
    g_processManager.remoteNumaInfo.usedInfo[1].used = 10;
    ClearRemoteMemUsed();
    EXPECT_EQ(0, g_processManager.remoteNumaInfo.usedInfo[1].used);
}

extern "C" void CalRemoteMemUsed(void);
TEST_F(ManageTest, TestCalRemoteMemUsedUsesRemoteNrPagesAfterMigrate)
{
    ProcessAttr attr = {};
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nrLocalNuma = 1;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    PidSlotAdd(&g_processManager, &attr);
    PmHeadAttr(&g_processManager)->next = nullptr;
    // 迁回结算值=0（已迁回），allocRemoteNrPages 仍=旧快照派生值
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 0) = 0;
    NM_AT(attr.strategyAttr.allocRemoteNrPages, 0, 0) = 18048;
    ClearRemoteMemUsed();
    CalRemoteMemUsed();
    // used 必须取结算值 0，而非滞后的快照派生值 18048
    EXPECT_EQ(0, NM_AT(g_processManager.remoteNumaInfo.privateUsedInfo, 0, 0).used);
    FreeProcessAttrArrays(&attr);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    free(g_processManager.remoteNumaInfo.privateInFlight);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
    g_processManager.remoteNumaInfo.privateInFlight = nullptr;
}

extern "C" uint64_t MBToPage(uint64_t size);
TEST_F(ManageTest, TestCalcRemoteBorrowPages)
{
    uint32_t ret;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    ret = MBToPage(100);
    EXPECT_EQ(25600, ret);

    g_processManager.tracking.pageSize = PAGESIZE_2M;
    ret = MBToPage(100);
    EXPECT_EQ(50, ret);
}

extern "C" void NoAccountAlloc(int remoteNid, ProcessAttr *attr);
TEST_F(ManageTest, TestNoAccountAlloc)
{
    ProcessAttr attr;
    attr.walkPage.nrPages[1] = 1;

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(1));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00010001);
    NoAccountAlloc(1, &attr);
    EXPECT_EQ(1, NM_AT(attr.strategyAttr.allocRemoteNrPages, 0, 1));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestNoAccountAllocLocalNumaLen2)
{
    ProcessAttr attr;
    attr.walkPage.nrPages[2] = 2;

    MOCKER(GetNrLocalNuma).stubs().will(returnValue(2));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00010011);
    NoAccountAlloc(2, &attr);
    EXPECT_EQ(1, NM_AT(attr.strategyAttr.allocRemoteNrPages, 0, 2));
    EXPECT_EQ(1, NM_AT(attr.strategyAttr.allocRemoteNrPages, 1, 2));
    FreeProcessAttrArrays(&attr);
}

extern "C" void CalRemotePerLocalWithAccount(int remoteNid, ProcessAttr *attr);
TEST_F(ManageTest, TestCalRemotePerLocalWithAccount)
{
    uint32_t ret;
    ProcessAttr attr;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(1));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 0;
    NM_AT(attr.strategyAttr.allocRemoteNrPages, 0, 2) = 0;

    MOCKER(InAttrL1).stubs().will(returnValue(true));
    CalRemotePerLocalWithAccount(2, &attr);
    EXPECT_EQ(0, NM_AT(attr.strategyAttr.allocRemoteNrPages, 0, 2));
    FreeProcessAttrArrays(&attr);
}

extern "C" void CalNrPagesLocalTotalPerPid(ProcessAttr *attr);
TEST_F(ManageTest, TestCalNrPagesLocalTotalPerPid)
{
    ProcessAttr attr = {};
    g_processManager.nrLocalNuma = 4;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots)); PidSlotAdd(&g_processManager, &attr);
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 2;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) = 4;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4) = 6;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 3, 4) = 8;

    attr.walkPage.nrPages[0] = 2;
    attr.walkPage.nrPages[1] = 4;
    attr.walkPage.nrPages[2] = 6;
    attr.walkPage.nrPages[3] = 8;

    CalNrPagesLocalTotalPerPid(&attr);
    EXPECT_EQ(2, attr.strategyAttr.nrPagesPerLocalNuma[0]);
    EXPECT_EQ(4, attr.strategyAttr.nrPagesPerLocalNuma[1]);
    EXPECT_EQ(6, attr.strategyAttr.nrPagesPerLocalNuma[2]);
    EXPECT_EQ(8, attr.strategyAttr.nrPagesPerLocalNuma[3]);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalNrPagesLocalTotalPerPidTwo)
{
    ProcessAttr attr = {};
    g_processManager.nrLocalNuma = 4;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots)); PidSlotAdd(&g_processManager, &attr);
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 5) = 2;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 6) = 4;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 7) = 6;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 8) = 8;

    attr.walkPage.nrPages[0] = 1;
    attr.walkPage.nrPages[1] = 2;
    attr.walkPage.nrPages[2] = 3;
    attr.walkPage.nrPages[3] = 4;

    CalNrPagesLocalTotalPerPid(&attr);
    EXPECT_EQ(1, attr.strategyAttr.nrPagesPerLocalNuma[0]);
    EXPECT_EQ(2, attr.strategyAttr.nrPagesPerLocalNuma[1]);
    EXPECT_EQ(3, attr.strategyAttr.nrPagesPerLocalNuma[2]);
    EXPECT_EQ(4, attr.strategyAttr.nrPagesPerLocalNuma[3]);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalNrPagesLocalTotalPerPidKeepsSettledAccountBeforeNextScan)
{
    ProcessAttr attr = {};
    g_processManager.nrLocalNuma = 2;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(BIT(0) | BIT(3));
    attr.state = PROC_IDLE;

    // 迁出已成功结算，但 walkPage 仍是迁出前的旧快照。
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 512;
    attr.walkPage.nrPages[3] = 0;

    CalNrPagesLocalTotalPerPid(&attr);

    // daemon 周期计算不得用旧快照清掉刚结算的账本；下次
    // BuildPidData 会在获得新 pagemap 后由 CalibratePairAccount 校准。
    EXPECT_EQ(512U, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1));
    FreeProcessAttrArrays(&attr);
}

extern "C" void CalNrPagesLocalTotal(void);
TEST_F(ManageTest, TestCalNrPagesLocalTotal)
{
    ProcessAttr attr = {};
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots)); PidSlotAdd(&g_processManager, &attr);
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    PmHeadAttr(&g_processManager)->next = nullptr;
    NM_AT(PmHeadAttr(&g_processManager)->strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 2;
    PmHeadAttr(&g_processManager)->walkPage.nrPages[0] = 2;
    CalNrPagesLocalTotal();
    EXPECT_EQ(2, PmHeadAttr(&g_processManager)->strategyAttr.nrPagesPerLocalNuma[0]);
    FreeProcessAttrArrays(&attr);
}

extern "C" void CalRemoteNumaAllocPerPid(int i, int j, uint32_t tmpNrPagesToUse,
                                         uint32_t *tmpMaxAllocNrPages);
TEST_F(ManageTest, TestCalRemoteNumaAllocPerPid)
{
    uint32_t tmp[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES] = {0};

    ProcessAttr attr = {};
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    PmHeadAttr(&g_processManager)->next = nullptr;

    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_processManager.nr[0] = 100;
    tmp[0][4] = 100;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.strategyAttr.nrPagesPerLocalNuma[0] = 10;
    NM_AT(attr.strategyAttr.initRemoteMemRatio, 0, 4) = 50;
    NM_AT(attr.strategyAttr.l2RemoteMemRatio, 0, 4) = 20;

    CalRemoteNumaAllocPerPid(0, 4, 100, &tmp[0][0]);

    EXPECT_EQ(50, NM_AT(attr.strategyAttr.l2RemoteMemRatio, 0, 4));
    FreeProcessAttrArrays(&attr);
}

extern "C" void CalRemoteNumaSizeAllocPerNuma(void);
TEST_F(ManageTest, TestCalRemoteNumaSizeAllocPerNuma)
{
    ProcessAttr attr = {};
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots)); PidSlotAdd(&g_processManager, &attr);
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 0, 4) = 300;
    PmHeadAttr(&g_processManager)->next = nullptr;
    attr.strategyAttr.nrPagesPerLocalNuma[0] = 10;
    NM_AT(attr.strategyAttr.initRemoteMemRatio, 0, 4) = 50;

    CalRemoteNumaSizeAllocPerNuma();
    EXPECT_EQ(50, NM_AT(PmHeadAttr(&g_processManager)->strategyAttr.l2RemoteMemRatio, 0, 4));
    FreeProcessAttrArrays(&attr);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

extern "C" void CalcMigrateNrPagesPerPidMultiNuma(void);
TEST_F(ManageTest, TestCalcMigrateNrPagesPerPidMultiNuma)
{
    g_runMode = WATERLINE_MODE;
    ProcessAttr attr = {};
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    g_processManager.remoteNumaInfo.usedInfo[4].size = 300;
    PmHeadAttr(&g_processManager)->next = nullptr;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    /* remoteNumaInfo 私有数组在真实运行时由 InitRemoteNumaInfoArrays 在内核
     * 上报 nrLocalNuma 后分配，DT 中需显式模拟，否则下游链路解引用空指针 */
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    attr.strategyAttr.nrPagesPerLocalNuma[0] = 10;
    NM_AT(attr.strategyAttr.initRemoteMemRatio, 0, 4) = 50;

    CalcMigrateNrPagesPerPidMultiNuma();
    EXPECT_EQ(0, NM_AT(PmHeadAttr(&g_processManager)->strategyAttr.l2RemoteMemRatio, 0, 4));
    FreeProcessAttrArrays(&attr);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

TEST_F(ManageTest, TestSetRemoteNumaInfo)
{
    int ret;
    struct RemoteNumaInfo *borrowMem = &g_processManager.remoteNumaInfo;
    for (int j = 0; j < SMAP_MAX_NUMNODES; j++) {
        borrowMem->usedInfo[j].size = 0;
    }
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    ASSERT_EQ(0, borrowMem->usedInfo[5].size);
    MOCKER(SyncOneNumaConfig).stubs().will(returnValue(0));
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    ret = SetRemoteNumaInfo(0, 5, 100);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(50, borrowMem->usedInfo[5].size);
    borrowMem->usedInfo[5].size = 0;

    g_processManager.tracking.pageSize = PAGESIZE_4K;
    ret = SetRemoteNumaInfo(0, 5, 100);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(100 << 8, borrowMem->usedInfo[5].size);
    borrowMem->usedInfo[5].size = 0;
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

TEST_F(ManageTest, TestSetRemoteNumaInfoRefreshesFresh)
{
    // SetRemoteNumaInfo 设 fresh=false 后应同步重算置 fresh=true，否则
    // migrate_back 紧接着 CheckPrivateBorrowUsed 会因 fresh=false 死等异步
    // 重算（daemon migPeriod / per-pid 下次扫描）而超时
    struct RemoteNumaInfo *borrowMem = &g_processManager.remoteNumaInfo;
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    MOCKER(SyncOneNumaConfig).stubs().will(returnValue(0));
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    int ret = SetRemoteNumaInfo(0, 5, 100); // 列即远端绝对 nid 5
    EXPECT_EQ(0, ret);
    EXPECT_EQ(true, borrowMem->usedInfo[5].ifUsedFreshed);
    EXPECT_EQ(true, NM_AT(borrowMem->privateUsedInfo, 0, 5).ifUsedFreshed);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    free(g_processManager.remoteNumaInfo.privateInFlight);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
    g_processManager.remoteNumaInfo.privateInFlight = nullptr;
}

TEST_F(ManageTest, TestSetRemoteNumaInfoError)
{
    int ret;
    struct RemoteNumaInfo *borrowMem = &g_processManager.remoteNumaInfo;
    for (int j = 0; j < SMAP_MAX_NUMNODES; j++) {
        borrowMem->usedInfo[j].size = 0;
    }
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, borrowMem->usedInfo[5].size);
    MOCKER(SyncOneNumaConfig).stubs().will(returnValue(-EINVAL));
    ret = SetRemoteNumaInfo(0, 5, 100);
    EXPECT_EQ(-EBADF, ret);
    EXPECT_EQ(0, borrowMem->usedInfo[5].size);
}

TEST_F(ManageTest, TestSetRemoteNumaInfoShared)
{
    int ret;
    struct RemoteNumaInfo *borrowMem = &g_processManager.remoteNumaInfo;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    for (int j = 0; j < SMAP_MAX_NUMNODES; j++) {
        borrowMem->usedInfo[j].size = 0;
        borrowMem->sharedSize[j] = 0;
    }
    MOCKER(SyncOneNumaConfig).stubs().will(returnValue(0));
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    ret = SetRemoteNumaInfo(NUMA_NO_NODE, 5, 100);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(100, borrowMem->sharedSize[5]);
    EXPECT_EQ(50, borrowMem->usedInfo[5].size);
    borrowMem->sharedSize[5] = 0;
    borrowMem->usedInfo[5].size = 0;

    g_processManager.tracking.pageSize = PAGESIZE_4K;
    ret = SetRemoteNumaInfo(NUMA_NO_NODE, 5, 100);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(100, borrowMem->sharedSize[5]);
    EXPECT_EQ(100 << 8, borrowMem->usedInfo[5].size);
    borrowMem->sharedSize[5] = 0;
    borrowMem->usedInfo[5].size = 0;
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

TEST_F(ManageTest, TestSetRemoteNumaInfoInvalidDestNid)
{
    int ret;
    struct RemoteNumaInfo *borrowMem = &g_processManager.remoteNumaInfo;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    for (int j = 0; j < SMAP_MAX_NUMNODES; j++) {
        borrowMem->usedInfo[j].size = 0;
        borrowMem->sharedSize[j] = 0;
    }
    ret = SetRemoteNumaInfo(0, 2, 100);
    EXPECT_EQ(-EBADF, ret);
    EXPECT_EQ(0, NM_AT(borrowMem->privateSize, 0, 2));
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

TEST_F(ManageTest, TestSetRemoteNumaInfoInvalidSrcNid)
{
    int ret;
    struct RemoteNumaInfo *borrowMem = &g_processManager.remoteNumaInfo;
    g_processManager.nrLocalNuma = 4;
    for (int j = 0; j < SMAP_MAX_NUMNODES; j++) {
        borrowMem->usedInfo[j].size = 0;
    }
    ret = SetRemoteNumaInfo(5, 5, 100);
    EXPECT_EQ(-EBADF, ret);
}

extern "C" bool CheckBorrowUsed(int destNid);
TEST_F(ManageTest, TestCheckBorrowUsed)
{
    bool ret;
    g_processManager.nrLocalNuma = 4;
    g_processManager.remoteNumaInfo.usedInfo[4].used = 10;
    g_processManager.remoteNumaInfo.usedInfo[4].size = 5;
    MOCKER(EnvMsleep).stubs();
    ret = CheckBorrowUsed(4);
    EXPECT_EQ(false, ret);
}

TEST_F(ManageTest, TestCheckBorrowUsedTwo)
{
    bool ret;
    g_processManager.nrLocalNuma = 1;
    g_processManager.remoteNumaInfo.usedInfo[1].used = 1;
    g_processManager.remoteNumaInfo.usedInfo[1].size = 5;
    g_processManager.remoteNumaInfo.usedInfo[1].ifUsedFreshed = false;
    MOCKER(EnvMsleep).stubs();
    ret = CheckBorrowUsed(1);
    EXPECT_EQ(false, ret);
}

extern "C" bool CheckPrivateBorrowUsed(int destNid);
TEST_F(ManageTest, CheckPrivateBorrowUsedWithoutNuma)
{
    g_processManager.nrLocalNuma = 1;
    g_processManager.remoteNumaInfo = {};
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(1));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    bool ret = CheckPrivateBorrowUsed(2);
    EXPECT_EQ(false, ret);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

extern "C" bool CheckPrivateBorrowUsed(int destNid);
TEST_F(ManageTest, CheckPrivateBorrowUsed)
{
    g_processManager.nrLocalNuma = 1;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(1));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    NM_AT(g_processManager.remoteNumaInfo.privateUsedInfo, 0, 2).ifUsedFreshed = true;
    MOCKER(EnvMsleep).stubs();
    bool ret = CheckPrivateBorrowUsed(2);
    EXPECT_EQ(true, ret);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

TEST_F(ManageTest, TestCheckReadyMigrateBackSharedReady)
{
    bool ret;
    ProcessAttr attr = {};
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    PmHeadAttr(&g_processManager)->next = nullptr;
    g_processManager.nrLocalNuma = 4;
    PmHeadAttr(&g_processManager)->numaAttr.numaNodes = BmFromWord(1);
    g_processManager.remoteNumaInfo.sharedSize[5] = 1;
    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(EnvMsleep).stubs();
    MOCKER(CheckBorrowUsed).stubs().will(returnValue(true));
    MOCKER(CheckPrivateBorrowUsed).stubs().will(returnValue(true));
    ret = CheckReadyMigrateBack(5);
    EXPECT_EQ(true, ret);
}

TEST_F(ManageTest, TestCheckReadyMigrateBackTwo)
{
    bool ret;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nrLocalNuma = 4;
    MOCKER(CheckBorrowUsed).stubs().will(returnValue(true));
    ret = CheckReadyMigrateBack(5);
    EXPECT_EQ(true, ret);
}

TEST_F(ManageTest, TestCheckReadyMigrateBackInvalidNode)
{
    g_processManager.nrLocalNuma = 4;
    EXPECT_FALSE(CheckReadyMigrateBack(3));
    EXPECT_FALSE(CheckReadyMigrateBack(SMAP_MAX_NUMNODES));
}

TEST_F(ManageTest, TestCheckPrivateBorrowUsedSizeZeroAllowsMigrateBack)
{
    g_processManager.nrLocalNuma = 1;
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    NM_AT(g_processManager.remoteNumaInfo.privateUsedInfo, 0, 2).used = 18048;
    NM_AT(g_processManager.remoteNumaInfo.privateUsedInfo, 0, 2).size = 0;
    NM_AT(g_processManager.remoteNumaInfo.privateUsedInfo, 0, 2).ifUsedFreshed = true;
    MOCKER(EnvMsleep).stubs();
    bool ret = CheckPrivateBorrowUsed(2); // 列即远端绝对 nid 2
    EXPECT_EQ(true, ret);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    free(g_processManager.remoteNumaInfo.privateInFlight);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
    g_processManager.remoteNumaInfo.privateInFlight = nullptr;
}

TEST_F(ManageTest, TestCheckBorrowUsedSizeZeroAllowsMigrateBack)
{
    g_processManager.nrLocalNuma = 4;
    g_processManager.remoteNumaInfo.usedInfo[4].used = 18048;
    g_processManager.remoteNumaInfo.usedInfo[4].size = 0;
    g_processManager.remoteNumaInfo.usedInfo[4].ifUsedFreshed = true;
    MOCKER(EnvMsleep).stubs();
    bool ret = CheckBorrowUsed(4); // 下标即远端绝对 nid 4
    EXPECT_EQ(true, ret);
}

TEST_F(ManageTest, TestCalcMigrateNrPagesPerPidMultiNumaClearsUsedWhenNoPid)
{
    // SetUp 已 memset slots -> nr == 0，验证残留 used 被清零
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    NM_AT(g_processManager.remoteNumaInfo.privateUsedInfo, 0, 0).used = 18048;
    NM_AT(g_processManager.remoteNumaInfo.privateUsedInfo, 0, 0).ifUsedFreshed = true;
    g_processManager.remoteNumaInfo.usedInfo[0].used = 18048;
    g_processManager.remoteNumaInfo.usedInfo[0].ifUsedFreshed = true;
    CalcMigrateNrPagesPerPidMultiNuma();
    EXPECT_EQ(0, NM_AT(g_processManager.remoteNumaInfo.privateUsedInfo, 0, 0).used);
    EXPECT_EQ(0, g_processManager.remoteNumaInfo.usedInfo[0].used);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    free(g_processManager.remoteNumaInfo.privateInFlight);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
    g_processManager.remoteNumaInfo.privateInFlight = nullptr;
}

extern "C" int IsPidArrInState(pid_t *pidArr, int len, enum ProcessState state);
extern "C" int IsPidArrayStateChangeReady(pid_t *pidArr, int len, int enable);
TEST_F(ManageTest, TestIsPidArrInStateInvalid)
{
    ProcessAttr pid = {.state = PROC_IDLE};
    pid_t pidArr[] = {1, 2};

    int ret = IsPidArrayStateChangeReady(nullptr, 2, 1);
    EXPECT_EQ(-EINVAL, ret);
    MOCKER(GetProcessAttr).stubs().will(returnValue((ProcessAttr *)nullptr)).then(returnValue(&pid));
    ret = IsPidArrayStateChangeReady(pidArr, 2, 1);
    EXPECT_EQ(1, ret);
}

TEST_F(ManageTest, TestIsPidArrInStateNormal)
{
    ProcessAttr pid1 = {.pid = 1, .state = PROC_MIGRATE};
    ProcessAttr pid2 = {.pid = 2, .state = PROC_MOVE};
    pid_t pidArr[] = {1, 2};

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    PidSlotAdd(&g_processManager, &pid2);
    int ret = IsPidArrayStateChangeReady(pidArr, 2, 0);
    EXPECT_EQ(0, ret);

    pid2.state = PROC_IDLE;
    ret = IsPidArrayStateChangeReady(pidArr, 2, 1);
    EXPECT_EQ(1, ret);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

TEST_F(ManageTest, TestIsPidArrInState)
{
    ProcessAttr pid1 = {.state = PROC_MOVE};
    ProcessAttr pid2 = {.state = PROC_MOVE};
    pid_t pidArr[] = {1, 2};

    MOCKER(GetProcessAttr).stubs().will(returnValue(&pid1)).then(returnValue(&pid2));
    int ret = IsPidArrInState(pidArr, 2, PROC_MOVE);
    EXPECT_EQ(1, ret);

    GlobalMockObject::verify();
    pid2.state = PROC_IDLE;
    MOCKER(GetProcessAttr).stubs().will(returnValue(&pid1)).then(returnValue(&pid2));
    ret = IsPidArrInState(pidArr, 2, PROC_MOVE);
    EXPECT_EQ(0, ret);
}

extern "C" void SetPidArrState(pid_t *pidArr, int len, enum ProcessState state, int enable);
TEST_F(ManageTest, TestSetPidArrState)
{
    ProcessAttr pid1 = {.pid = 1, .state = PROC_IDLE};
    ProcessAttr pid2 = {.pid = 2, .state = PROC_IDLE};
    pid_t pidArr[] = {1, 2};

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    PidSlotAdd(&g_processManager, &pid2);
    SetPidArrState(pidArr, 2, PROC_MOVE, 0);
    EXPECT_EQ(PROC_MOVE, pid1.state);
    EXPECT_EQ(PROC_MOVE, pid2.state);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

TEST_F(ManageTest, TestChangePidRemoteByNuma)
{
    int srcNid = 4;
    int destNid = 6;
    ProcessAttr pid1 = {};
    ProcessAttr pid2 = {};
    /* EqualToAttrL2 要求 L2 计数==1：pid1 L2 为 srcNid=4，pid2 L2 为 5 不匹配 */
    pid1.next = &pid2;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    PidSlotAdd(&g_processManager, &pid2);
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&pid1));
    pid1.numaAttr.numaNodes = BmFromWord(0b00010000);
    ASSERT_EQ(0, InitProcessAttrArrays(&pid2));
    pid2.numaAttr.numaNodes = BmFromWord(0b00100000);

    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(GetCurrentMaxNrPid).stubs().will(returnValue(2));
    MOCKER(AccessIoctlAddPid).stubs().will(returnValue(EINVAL));
    int ret = ChangePidRemoteByNuma(srcNid, destNid);
    EXPECT_EQ(EINVAL, ret);

    GlobalMockObject::verify();
    MOCKER(AccessIoctlAddPid).expects(once()).will(returnValue(0));
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    ret = ChangePidRemoteByNuma(srcNid, destNid);
    EXPECT_EQ(0, ret);
    FreeProcessAttrArrays(&pid1);
    FreeProcessAttrArrays(&pid2);
}

TEST_F(ManageTest, TestChangePidRemoteByNumaTwo)
{
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    int srcNid = 4;
    int destNid = 6;
    int ret = ChangePidRemoteByNuma(srcNid, destNid);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestChangePidRemoteByNumaSyncAllProcessConfigFail)
{
    int srcNid = 4;
    int destNid = 6;
    ProcessAttr pid1 = {};
    ProcessAttr pid2 = {};
    /* EqualToAttrL2 要求 L2 计数==1：pid1 L2 为 srcNid=4，pid2 L2 为 5 不匹配 */
    pid1.next = &pid2;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    PidSlotAdd(&g_processManager, &pid2);
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&pid1));
    pid1.numaAttr.numaNodes = BmFromWord(0b00010000);
    ASSERT_EQ(0, InitProcessAttrArrays(&pid2));
    pid2.numaAttr.numaNodes = BmFromWord(0b00100000);

    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(GetCurrentMaxNrPid).stubs().will(returnValue(2));
    MOCKER(AccessIoctlAddPid).stubs().will(returnValue(0));
    MOCKER(SyncAllProcessConfig).expects(once()).will(returnValue(-EBADF));
    int ret = ChangePidRemoteByNuma(srcNid, destNid);
    EXPECT_EQ(0, ret);
    FreeProcessAttrArrays(&pid1);
    FreeProcessAttrArrays(&pid2);
}

TEST_F(ManageTest, TestChangePidRemoteByPid)
{
    int srcNid = 4;
    int destNid = 6;
    int pidLen = 1;
    struct MigPidRemoteNumaIoctlMsg msg = {
        .pidCnt = 1,
    };
    msg.migResArray = (int *)calloc(1, sizeof(int));
    msg.payloads = (struct MigPayload *)malloc(sizeof(struct MigPayload));
    ProcessAttr pid1 = {};
    pid1.pid = 100;

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots)); PidSlotAdd(&g_processManager, &pid1);
    msg.payloads[0].pid = pid1.pid;
    msg.payloads[0].srcNid = 4;
    msg.payloads[0].destNid = 6;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&pid1));
    pid1.numaAttr.numaNodes = BmFromWord(0b00010001);

    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(AccessIoctlAddPid).stubs().will(returnValue(0));
    int ret = ChangePidRemoteByPid(&msg);
    EXPECT_EQ(0, ret);

    GlobalMockObject::verify();
    MOCKER(AccessIoctlAddPid).stubs().will(returnValue(EBADF));
    ret = ChangePidRemoteByPid(&msg);
    EXPECT_EQ(EBADF, ret);
    FreeProcessAttrArrays(&pid1);
    free(msg.migResArray);
    free(msg.payloads);
}

TEST_F(ManageTest, TestChangePidRemoteByPidDedupSamePid)
{
    struct MigPidRemoteNumaIoctlMsg msg = {
        .pidCnt = 2,
    };
    msg.migResArray = (int *)calloc(2, sizeof(int));
    msg.payloads = (struct MigPayload *)malloc(2 * sizeof(struct MigPayload));
    ProcessAttr pid1 = {};
    pid1.pid = 100;
    pid1.scanTime = 200;
    pid1.scanType = NORMAL_SCAN;
    g_processManager.nrLocalNuma = 1;
    ASSERT_EQ(0, InitProcessAttrArrays(&pid1));
    pid1.numaAttr.numaNodes = BmFromWord(0b00010001);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);

    msg.payloads[0].pid = pid1.pid;
    msg.payloads[0].srcNid = 4;
    msg.payloads[0].destNid = 6;
    msg.payloads[0].ratio = 100;
    msg.payloads[0].memSize = 0;
    msg.payloads[1].pid = pid1.pid;
    msg.payloads[1].srcNid = 5;
    msg.payloads[1].destNid = 6;
    msg.payloads[1].ratio = 100;
    msg.payloads[1].memSize = 0;

    g_runMode = WATERLINE_MODE;
    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(AccessIoctlAddPid).expects(once()).will(returnValue(0));
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    int ret = ChangePidRemoteByPid(&msg);
    EXPECT_EQ(0, ret);

    GlobalMockObject::verify();
    FreeProcessAttrArrays(&pid1);
    free(msg.migResArray);
    free(msg.payloads);
}

extern "C" void ChangePidRemoteMemory(ProcessAttr *attr, int srcNid, int destNid, uint64_t memSize, int ratio);
extern "C" int SetPayloadValue(struct AccessAddPidPayload *payload, struct MigPidRemoteNumaIoctlMsg *msg, int len);

/* WATERLINE + MIG_MEMSIZE_MODE：部分量迁移后源节点 L2 位必须保留，否则同源节点
 * 二次迁移会在 IsPidArrRemoteNumaMatch 处因 NotInAttrL2 返回 -ENXIO。
 * 判据为扣减后的 strategyAttr.memSize[l1node][srcNid]，非零即视为仍有剩余。 */
TEST_F(ManageTest, TestChangePidRemoteMemoryMemsizePartialKeepsSrcL2)
{
    g_runMode = WATERLINE_MODE;
    g_processManager.nrLocalNuma = 4;
    const int srcNid = 8;
    const int destNid = 9;
    const uint64_t srcTotal = 1024 * 1024; /* 1GB，单位 KB */

    ProcessAttr attr = {};
    attr.pid = 100;
    attr.migrateMode = MIG_MEMSIZE_MODE;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NumaBitmapSet(&attr.numaAttr.numaNodes, 0); /* 本地 numa0 */
    AddAttrL2(&attr, srcNid);
    NM_AT(attr.strategyAttr.memSize, 0, srcNid) = srcTotal;

    /* 迁 512MB < 1GB：扣减后源仍非零 → migOutAll=false → 源 L2 位保留，目的 L2 位新增。 */
    ChangePidRemoteMemory(&attr, srcNid, destNid, srcTotal / 2, 0);
    EXPECT_TRUE(InAttrL2(&attr, srcNid));
    EXPECT_TRUE(InAttrL2(&attr, destNid));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestChangePidRemoteMemoryMemsizeFullClearsSrcL2)
{
    g_runMode = WATERLINE_MODE;
    g_processManager.nrLocalNuma = 4;
    const int srcNid = 8;
    const int destNid = 9;
    const uint64_t srcTotal = 1024 * 1024;

    ProcessAttr attr = {};
    attr.pid = 100;
    attr.migrateMode = MIG_MEMSIZE_MODE;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NumaBitmapSet(&attr.numaAttr.numaNodes, 0);
    AddAttrL2(&attr, srcNid);
    NM_AT(attr.strategyAttr.memSize, 0, srcNid) = srcTotal;

    /* 全量迁出：扣减后源归零 → migOutAll=true → 源 L2 位清除，目的 L2 位新增。 */
    ChangePidRemoteMemory(&attr, srcNid, destNid, srcTotal, 0);
    EXPECT_FALSE(InAttrL2(&attr, srcNid));
    EXPECT_TRUE(InAttrL2(&attr, destNid));
    FreeProcessAttrArrays(&attr);
}

/* SetPayloadValue 构建 ioctl 用 transient payload 的 numaNodes，WATERLINE 下
 * MIG_MEMSIZE_MODE 需按 memSize >= strategyAttr.memSize 判定是否清除源位（与
 * ChangePidRemoteMemory 的持久位图语义保持一致）。 */
TEST_F(ManageTest, TestSetPayloadValueMemsizePartialKeepsSrcL2)
{
    g_runMode = WATERLINE_MODE;
    g_processManager.nrLocalNuma = 4;
    const int srcNid = 8;
    const int destNid = 9;
    const uint64_t srcTotal = 1024 * 1024;

    ProcessAttr attr = {};
    attr.pid = 100;
    attr.migrateMode = MIG_MEMSIZE_MODE;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NumaBitmapSet(&attr.numaAttr.numaNodes, 0);
    AddAttrL2(&attr, srcNid);
    NM_AT(attr.strategyAttr.memSize, 0, srcNid) = srcTotal;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    EnvMutexInit(&g_processManager.threadLock);

    struct MigPidRemoteNumaIoctlMsg msg = {.pidCnt = 1};
    msg.payloads = (struct MigPayload *)malloc(sizeof(struct MigPayload));
    msg.payloads[0].pid = attr.pid;
    msg.payloads[0].srcNid = srcNid;
    msg.payloads[0].destNid = destNid;
    msg.payloads[0].memSize = srcTotal / 2; /* 部分量 */
    msg.payloads[0].ratio = 0;

    struct AccessAddPidPayload payload[1] = {{0}};
    int ret = SetPayloadValue(payload, &msg, 1);
    EXPECT_EQ(1, ret);
    /* 部分量：源位保留，目的位新增。 */
    EXPECT_TRUE(NumaBitmapTest(&payload[0].numaNodes, srcNid));
    EXPECT_TRUE(NumaBitmapTest(&payload[0].numaNodes, destNid));
    NumaBitmapFree(&payload[0].numaNodes);
    FreeProcessAttrArrays(&attr);
    free(msg.payloads);
}

TEST_F(ManageTest, TestSetPayloadValueMemsizeFullClearsSrcL2)
{
    g_runMode = WATERLINE_MODE;
    g_processManager.nrLocalNuma = 4;
    const int srcNid = 8;
    const int destNid = 9;
    const uint64_t srcTotal = 1024 * 1024;

    ProcessAttr attr = {};
    attr.pid = 100;
    attr.migrateMode = MIG_MEMSIZE_MODE;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NumaBitmapSet(&attr.numaAttr.numaNodes, 0);
    AddAttrL2(&attr, srcNid);
    NM_AT(attr.strategyAttr.memSize, 0, srcNid) = srcTotal;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    EnvMutexInit(&g_processManager.threadLock);

    struct MigPidRemoteNumaIoctlMsg msg = {.pidCnt = 1};
    msg.payloads = (struct MigPayload *)malloc(sizeof(struct MigPayload));
    msg.payloads[0].pid = attr.pid;
    msg.payloads[0].srcNid = srcNid;
    msg.payloads[0].destNid = destNid;
    msg.payloads[0].memSize = srcTotal; /* 全量 */
    msg.payloads[0].ratio = 0;

    struct AccessAddPidPayload payload[1] = {{0}};
    int ret = SetPayloadValue(payload, &msg, 1);
    EXPECT_EQ(1, ret);
    /* 全量：源位清除，目的位新增。 */
    EXPECT_FALSE(NumaBitmapTest(&payload[0].numaNodes, srcNid));
    EXPECT_TRUE(NumaBitmapTest(&payload[0].numaNodes, destNid));
    NumaBitmapFree(&payload[0].numaNodes);
    FreeProcessAttrArrays(&attr);
    free(msg.payloads);
}

TEST_F(ManageTest, TestEnableProcessMigrateDisableInvalid)
{
    pid_t pidArr[] = {1};

    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(IsPidArrayStateChangeReady).stubs().will(returnValue(-EINVAL));
    int ret = EnableProcessMigrate(pidArr, 1, DISABLE_PROCESS_MIGRATE);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(ManageTest, TestEnableProcessMigrateDisableRetryFail)
{
    pid_t pidArr[] = {1};

    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(IsPidArrayStateChangeReady).stubs().will(returnValue(0));
    int ret = EnableProcessMigrate(pidArr, 1, DISABLE_PROCESS_MIGRATE);
    EXPECT_EQ(-ETIMEDOUT, ret);
}

TEST_F(ManageTest, TestEnableProcessMigrateDisableRetrySuccess)
{
    pid_t pidArr[] = {1};

    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(IsPidArrayStateChangeReady).stubs().will(returnValue(0)).then(returnValue(1));
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    MOCKER(SetPidArrState).expects(once());
    int ret = EnableProcessMigrate(pidArr, 1, DISABLE_PROCESS_MIGRATE);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestEnableProcessMigrateDisableNormal)
{
    pid_t pidArr[] = {1};

    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(IsPidArrayStateChangeReady).stubs().will(returnValue(1));
    MOCKER(SetPidArrState).expects(once());
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    int ret = EnableProcessMigrate(pidArr, 1, DISABLE_PROCESS_MIGRATE);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestEnableProcessMigrateEnableNormal)
{
    pid_t pidArr[] = {1};

    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(IsPidArrayStateChangeReady).stubs().will(returnValue(1));
    MOCKER(SetPidArrState).expects(once());
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    int ret = EnableProcessMigrate(pidArr, 1, ENABLE_PROCESS_MIGRATE);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMigrateBackAllowedInvalid)
{
    g_processManager.nrLocalNuma = 4;
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMigrateBackAllowed(0);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMigrateBackAllowedFail)
{
    int destNid = 4;
    ProcessAttr pid1 = {};
    pid1.state = PROC_MOVE;
    pid1.numaAttr.numaNodes = BmFromWord(0b00010001);
    g_processManager.nrLocalNuma = 4;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMigrateBackAllowed(destNid);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMigrateBackAllowedSuccess)
{
    int destNid = 4;
    int anotherNid = 5;
    ProcessAttr pid1 = {};
    ProcessAttr pid2 = {};
    pid1.state = PROC_MOVE;
    pid2.state = PROC_MOVE;
    pid1.numaAttr.numaNodes = BmFromWord(0b00100001);
    pid2.numaAttr.numaNodes = BmFromWord(0b00010001);
    pid2.next = &pid1;
    g_processManager.nrLocalNuma = 4;

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMigrateBackAllowed(destNid);
    EXPECT_EQ(1, ret);

    GlobalMockObject::verify();
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid2);
    PidSlotAdd(&g_processManager, &pid1);
    ret = IsRemoteNumaMigrateBackAllowed(destNid);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMoveAllowedInvalid)
{
    g_processManager.nrLocalNuma = 4;
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMoveAllowed(0);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMoveAllowedFail)
{
    int destNid = 4;
    ProcessAttr pid1;
    pid1.state = PROC_MIGRATE;
    pid1.numaAttr.numaNodes = BmFromWord(0b00010001);
    g_processManager.nrLocalNuma = 4;

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMoveAllowed(destNid);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMoveAllowedSuccess)
{
    int destNid = 4;
    ProcessAttr pid1;
    ProcessAttr pid2;
    pid1.state = PROC_MIGRATE;
    pid2.state = PROC_MOVE;
    pid1.numaAttr.numaNodes = BmFromWord(0b00100001);
    pid2.numaAttr.numaNodes = BmFromWord(0b00010001);
    pid1.next = &pid2;
    pid2.next = nullptr;
    g_processManager.nrLocalNuma = 4;

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    PidSlotAdd(&g_processManager, &pid2);
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMoveAllowed(destNid);
    EXPECT_EQ(1, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMoveAllowedSuccessTwo)
{
    int destNid = 4;
    ProcessAttr pid1;
    ProcessAttr pid2;
    pid1.state = PROC_MIGRATE;
    pid2.state = PROC_MOVE;
    pid1.numaAttr.numaNodes = BmFromWord(0b00100001);
    pid2.numaAttr.numaNodes = BmFromWord(0b00010001);
    pid1.next = &pid2;
    pid2.next = nullptr;
    g_processManager.nrLocalNuma = 5;

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    PidSlotAdd(&g_processManager, &pid2);
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMoveAllowed(destNid);
    EXPECT_EQ(-22, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMoveAllowedSuccessThree)
{
    int destNid = 7;
    ProcessAttr pid1;
    ProcessAttr pid2;
    pid1.state = PROC_MIGRATE;
    pid2.state = PROC_MOVE;
    pid1.numaAttr.numaNodes = BmFromWord(0b00100001);
    pid2.numaAttr.numaNodes = BmFromWord(0b00010001);
    pid1.next = &pid2;
    pid2.next = nullptr;
    g_processManager.nrLocalNuma = 2;

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    PidSlotAdd(&g_processManager, &pid2);
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMoveAllowed(destNid);
    EXPECT_EQ(1, ret);
}

TEST_F(ManageTest, TestIsRemoteNumaMoveAllowedSuccessFour)
{
    int destNid = 4;
    ProcessAttr pid1;
    ProcessAttr pid2;
    pid1.state = PROC_BACK;
    pid2.state = PROC_BACK;
    pid1.numaAttr.numaNodes = BmFromWord(0b00010001);
    pid2.numaAttr.numaNodes = BmFromWord(0b00010001);
    pid1.next = &pid2;
    pid2.next = nullptr;
    g_processManager.nrLocalNuma = 4;

    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &pid1);
    PidSlotAdd(&g_processManager, &pid2);
    EnvMutexInit(&g_processManager.threadLock);
    int ret = IsRemoteNumaMoveAllowed(destNid);
    EXPECT_EQ(0, ret);
}

extern "C" bool MigOutIsDone(ProcessAttr *attr, bool *isMultiNumaPid);
const int NR_PAGES_L1 = 5;
const int NR_PAGE = 10;
const pid_t PID = 123;
TEST_F(ManageTest, TestMigOutIsDoneSuccess)
{
    bool ret;
    pid_t pid = PID;
    bool isMultiNumaPid = false;
    ProcessAttr attr = {};
    attr.walkPage.nrPages[0] = NR_PAGES_L1;
    attr.walkPage.nrPages[4] = NR_PAGES_L1;
    attr.walkPage.nrPage = NR_PAGE;
    attr.pid = PID;
    attr.migrateMode = MIG_MEMSIZE_MODE;
    attr.migrateParam[0].nid = 4;
    attr.migrateParam[0].memSize = 10240;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    ret = MigOutIsDone(&attr, &isMultiNumaPid);
    EXPECT_EQ(false, ret);

    attr.numaAttr.numaNodes = BmFromWord(0b00010001);
    attr.remoteNumaCnt = 1;
    attr.pid = PID;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    ret = MigOutIsDone(&attr, &isMultiNumaPid);
    EXPECT_EQ(true, ret);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestMigOutIsDoneSingleRemoteUsesRemotePages)
{
    bool isMultiNumaPid = false;
    ProcessAttr attr = {};

    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.migrateMode = MIG_MEMSIZE_MODE;
    attr.numaAttr.numaNodes = BmFromWord(0b00010001);
    attr.remoteNumaCnt = 1;
    attr.migrateParam[0].nid = 4;
    attr.migrateParam[0].memSize = 1024 * 1000;
    attr.walkPage.nrPages[0] = 200;
    attr.walkPage.nrPages[4] = 0;
    attr.walkPage.nrPage = 1000;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 500;

    EXPECT_TRUE(MigOutIsDone(&attr, &isMultiNumaPid));
    EXPECT_FALSE(isMultiNumaPid);

    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 499;
    attr.walkPage.nrPages[4] = 499;
    EXPECT_FALSE(MigOutIsDone(&attr, &isMultiNumaPid));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestMigOutIsDoneZeroTargetRequiresFreshSnapshotAndEmptyAccount)
{
    bool isMultiNumaPid = false;
    ProcessAttr attr = {};

    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.nrLocalNuma = 4;
    attr.migrateMode = MIG_MEMSIZE_MODE;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00010001);
    attr.remoteNumaCnt = 1;
    attr.migrateParam[0].nid = 4;
    attr.migrateParam[0].memSize = 0;
    attr.walkPage.nrPages[0] = 100;
    attr.walkPage.nrPages[4] = 0;
    attr.walkPage.nrPage = 100;
    attr.syncWaitRemoteEmpty = true;

    EXPECT_FALSE(MigOutIsDone(&attr, &isMultiNumaPid));

    attr.syncWaitRemoteEmptySnapshotValid = true;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 64;
    EXPECT_FALSE(MigOutIsDone(&attr, &isMultiNumaPid));

    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 0;
    EXPECT_TRUE(MigOutIsDone(&attr, &isMultiNumaPid));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestMigOutIsDonePendingTargetKeepsWaiting)
{
    bool isMultiNumaPid = false;
    ProcessAttr attr = {};

    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.nrLocalNuma = 4;
    attr.migrateMode = MIG_MEMSIZE_MODE;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00010001);
    attr.remoteNumaCnt = 1;
    /* 上一轮迁出遗留的旧目标：500 页。 */
    attr.migrateParam[0].nid = 4;
    attr.migrateParam[0].memSize = 1024 * 1000;
    attr.walkPage.nrPages[0] = 200;
    attr.walkPage.nrPages[4] = 500;
    attr.walkPage.nrPage = 1000;
    /* 旧账本恰好等于旧目标：若无 pending 守卫，这里会被误判为迁移完成。 */
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 500;
    /* 新 memSize=0 配置因 PROC_MIGRATE 进入 pending，尚未生效。 */
    attr.pendingTargetConfigValid = true;

    EXPECT_FALSE(MigOutIsDone(&attr, &isMultiNumaPid));
    EXPECT_FALSE(isMultiNumaPid);

    /* 多 NUMA 虚机同样被 pending 拦截，且 isMultiNumaPid 标志保持正确。 */
    isMultiNumaPid = false;
    attr.type = VM_TYPE;
    attr.remoteNumaCnt = 2;
    attr.migrateParam[1].nid = 5;
    attr.migrateParam[1].memSize = 0;
    EXPECT_FALSE(MigOutIsDone(&attr, &isMultiNumaPid));
    EXPECT_TRUE(isMultiNumaPid);

    /* 无 pending 时保持原判定行为：旧账本 == 旧目标 → 完成。 */
    attr.pendingTargetConfigValid = false;
    attr.remoteNumaCnt = 1;
    EXPECT_TRUE(MigOutIsDone(&attr, &isMultiNumaPid));
    FreeProcessAttrArrays(&attr);
}

// Helper function to convert KB to pages for testing
static uint64_t KBToPages(uint64_t kb, uint32_t pageSize)
{
    return kb * KIB / pageSize;
}

// Global NUMA page snapshot for single-remote configuration tests.
static uint64_t g_testPagesPerNuma[SMAP_MAX_NUMNODES] = {0};

static int MockGetPidNumaPagesFromNumaMaps(pid_t pid, uint64_t numaPages[SMAP_MAX_NUMNODES], bool onlyHuge)
{
    (void)pid;
    (void)onlyHuge;
    memcpy(numaPages, g_testPagesPerNuma, sizeof(g_testPagesPerNuma));
    return 0;
}

extern "C" int SetSingleRemoteNumaConfig(ProcessAttr *attr, ProcessParam *param, int nrLocalNuma,
                                         const uint64_t pagesPerNuma[SMAP_MAX_NUMNODES]);
extern "C" void MigratePagesToRemote(ProcessAttr *attr, int remoteNid, const uint64_t pagesPerNuma[SMAP_MAX_NUMNODES],
                                     uint64_t pagesToMigrate);
extern "C" void RecallPagesFromRemote(ProcessAttr *attr, int remoteNid, uint64_t pagesToRecall);

/*
 * Test SetSingleRemoteNumaConfig: First migration (no existing pages on remote)
 * Scenario: Process with 3GB memory, first migration set to 2GB
 * Expected: memSize[0][4] should be 2GB (pages based on local NUMA 0)
 */
TEST_F(ManageTest, TestSetSingleRemoteNumaConfig_FirstMigration)
{
    g_processManager.nrLocalNuma = 4;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessAttr attr = {};
    attr.pid = 1234;

    ProcessParam param = {};
    param.count = 1;
    param.numaParam[0].nid = 4;                 // Remote NUMA 4 (absolute nid)
    param.numaParam[0].memSize = 2 * GIB / KIB; // 2GB in KB
    param.numaParam[0].ratio = 50;

    memset(g_testPagesPerNuma, 0, sizeof(g_testPagesPerNuma));
    g_testPagesPerNuma[0] = KBToPages(3 * GIB / KIB, PAGESIZE_4K); // Local NUMA 0 has 3GB (in pages)
    g_testPagesPerNuma[4] = 0;                                     // Remote NUMA has 0 pages

    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(InAttrL1).stubs().will(returnValue(true));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000001); // L1: NUMA 0

    SetSingleRemoteNumaConfig(&attr, &param, 4, g_testPagesPerNuma);

    // First migration: 2GB target, 0 existing -> should allocate 2GB
    uint64_t expectedPages = KBToPages(2 * GIB / KIB, PAGESIZE_4K);
    uint64_t expectedMemSize = expectedPages * (PAGESIZE_4K / KIB);
    EXPECT_EQ(expectedMemSize, NM_AT(attr.strategyAttr.memSize, 0, 4));
    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ(4, attr.migrateParam[0].nid);
    EXPECT_EQ(2 * GIB / KIB, attr.migrateParam[0].memSize);
    FreeProcessAttrArrays(&attr);
}

/*
 * Test SetSingleRemoteNumaConfig: Migration size increased (positive migration)
 * Scenario: Remote already has 2GB, user sets new target to 3GB
 * Expected: memSize records 3GB target, remoteNrPagesAfterMigrate records 2GB existing pages
 */
TEST_F(ManageTest, TestSetSingleRemoteNumaConfig_IncreaseMigration)
{
    g_processManager.nrLocalNuma = 4;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000001); // L1: NUMA 0

    // Simulate existing migration: remote already has 2GB
    uint64_t existingPages = KBToPages(2 * GIB / KIB, PAGESIZE_4K);
    NM_AT(attr.strategyAttr.memSize, 0, 4) = existingPages * (PAGESIZE_4K / KIB);

    ProcessParam param = {};
    param.count = 1;
    param.numaParam[0].nid = 4;                 // Remote NUMA 4 (absolute nid)
    param.numaParam[0].memSize = 3 * GIB / KIB; // New target: 3GB in KB
    param.numaParam[0].ratio = 50;

    memset(g_testPagesPerNuma, 0, sizeof(g_testPagesPerNuma));
    g_testPagesPerNuma[0] = KBToPages(1 * GIB / KIB, PAGESIZE_4K); // Local NUMA 0 now has 1GB
    g_testPagesPerNuma[4] = existingPages;                         // Remote NUMA has 2GB (already migrated)

    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(InAttrL1).stubs().will(returnValue(true));

    SetSingleRemoteNumaConfig(&attr, &param, 4, g_testPagesPerNuma);

    // Increase: 3GB target - 2GB existing = 1GB to add
    // Local NUMA 0 has 1GB, so can add 1GB
    uint64_t expectedPages = KBToPages(3 * GIB / KIB, PAGESIZE_4K);
    uint64_t expectedMemSize = expectedPages * (PAGESIZE_4K / KIB);
    EXPECT_EQ(expectedMemSize, NM_AT(attr.strategyAttr.memSize, 0, 4));
    EXPECT_EQ((uint32_t)existingPages, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ(3 * GIB / KIB, attr.migrateParam[0].memSize);
    FreeProcessAttrArrays(&attr);
}

/*
 * Test SetSingleRemoteNumaConfig: Migration size unchanged (no operation)
 * Scenario: Remote already has 2GB, user sets new target to 2GB
 * Expected: memSize should remain unchanged
 */
TEST_F(ManageTest, TestSetSingleRemoteNumaConfig_NoChange)
{
    g_processManager.nrLocalNuma = 4;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000001); // L1: NUMA 0

    // Simulate existing migration: remote already has 2GB
    uint64_t existingPages = KBToPages(2 * GIB / KIB, PAGESIZE_4K);
    NM_AT(attr.strategyAttr.memSize, 0, 4) = existingPages * (PAGESIZE_4K / KIB);

    ProcessParam param = {};
    param.count = 1;
    param.numaParam[0].nid = 4;                 // Remote NUMA 4 (absolute nid)
    param.numaParam[0].memSize = 2 * GIB / KIB; // New target: 2GB in KB (same as existing)
    param.numaParam[0].ratio = 50;

    memset(g_testPagesPerNuma, 0, sizeof(g_testPagesPerNuma));
    g_testPagesPerNuma[0] = KBToPages(1 * GIB / KIB, PAGESIZE_4K); // Local NUMA 0 has 1GB
    g_testPagesPerNuma[4] = existingPages;                         // Remote NUMA has 2GB

    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(InAttrL1).stubs().will(returnValue(true));

    SetSingleRemoteNumaConfig(&attr, &param, 4, g_testPagesPerNuma);

    // No change: memSize should remain the same
    uint64_t expectedMemSize = existingPages * (PAGESIZE_4K / KIB);
    EXPECT_EQ(expectedMemSize, NM_AT(attr.strategyAttr.memSize, 0, 4));
    EXPECT_EQ((uint32_t)existingPages, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ(2 * GIB / KIB, attr.migrateParam[0].memSize);
    FreeProcessAttrArrays(&attr);
}

/*
 * Test SetSingleRemoteNumaConfig: Migration size decreased (negative migration / recall)
 * Scenario: Remote already has 2GB, user sets new target to 1GB
 * Expected: memSize should decrease by 1GB (using -=)
 */
TEST_F(ManageTest, TestSetSingleRemoteNumaConfig_DecreaseMigration)
{
    g_processManager.nrLocalNuma = 4;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000001); // L1: NUMA 0

    // Simulate existing migration: remote already has 2GB
    uint64_t existingPages = KBToPages(2 * GIB / KIB, PAGESIZE_4K);
    NM_AT(attr.strategyAttr.memSize, 0, 4) = existingPages * (PAGESIZE_4K / KIB);

    ProcessParam param = {};
    param.count = 1;
    param.numaParam[0].nid = 4;                 // Remote NUMA 4 (absolute nid)
    param.numaParam[0].memSize = 1 * GIB / KIB; // New target: 1GB in KB (less than existing 2GB)
    param.numaParam[0].ratio = 25;

    memset(g_testPagesPerNuma, 0, sizeof(g_testPagesPerNuma));
    g_testPagesPerNuma[0] = KBToPages(1 * GIB / KIB, PAGESIZE_4K); // Local NUMA 0 has 1GB
    g_testPagesPerNuma[4] = existingPages;                         // Remote NUMA has 2GB

    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(InAttrL1).stubs().will(returnValue(true));

    SetSingleRemoteNumaConfig(&attr, &param, 4, g_testPagesPerNuma);

    // Decrease: 2GB existing - 1GB target = 1GB to recall
    // memSize should decrease from 2GB to 1GB
    uint64_t expectedPages = KBToPages(1 * GIB / KIB, PAGESIZE_4K);
    uint64_t expectedMemSize = expectedPages * (PAGESIZE_4K / KIB);
    EXPECT_EQ(expectedMemSize, NM_AT(attr.strategyAttr.memSize, 0, 4));
    EXPECT_EQ((uint32_t)existingPages, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ(1 * GIB / KIB, attr.migrateParam[0].memSize);
    FreeProcessAttrArrays(&attr);
}

/* Migration target updates must preserve the PID's current scan/migrate periods. */
extern "C" int ConfigureMigrationTargetsWithCapacityPolicy(ProcessAttr *attr, const ProcessTargetConfig *config,
                                                           bool ignoreRemoteCapacity, bool skipRemoteResidencyCheck);

static int SetIncreasedMemSizeForTest(ProcessAttr *attr, const ProcessTargetConfig *config, bool ignoreRemoteCapacity,
                                      bool skipRemoteResidencyCheck)
{
    (void)config;
    (void)ignoreRemoteCapacity;
    (void)skipRemoteResidencyCheck;
    attr->remoteNumaCnt = 1;
    attr->migrateParam[0].nid = 4;
    attr->migrateParam[0].memSize = 3 * GIB / KIB; // increased: 1GB -> 3GB
    return 0;
}

static int SetDecreasedMemSizeForTest(ProcessAttr *attr, const ProcessTargetConfig *config, bool ignoreRemoteCapacity,
                                      bool skipRemoteResidencyCheck)
{
    (void)config;
    (void)ignoreRemoteCapacity;
    (void)skipRemoteResidencyCheck;
    attr->remoteNumaCnt = 1;
    attr->migrateParam[0].nid = 4;
    attr->migrateParam[0].memSize = 1 * GIB / KIB; // decreased: 3GB -> 1GB
    return 0;
}

static int SetUnchangedMemSizeForTest(ProcessAttr *attr, const ProcessTargetConfig *config, bool ignoreRemoteCapacity,
                                      bool skipRemoteResidencyCheck)
{
    (void)config;
    (void)ignoreRemoteCapacity;
    (void)skipRemoteResidencyCheck;
    attr->remoteNumaCnt = 1;
    attr->migrateParam[0].nid = 4;
    attr->migrateParam[0].memSize = 2 * GIB / KIB; // unchanged: 2GB -> 2GB
    return 0;
}

TEST_F(ManageTest, TestPrepareProcessManageCandidateMemSizeIncreasePreservesPidPeriod)
{
    ProcessAttr active = {};
    active.pid = 1234;
    active.remoteNumaCnt = 1;
    active.migrateParam[0].nid = 4;
    active.migrateParam[0].memSize = 1 * GIB / KIB; // old target: 1GB
    active.isFirstScan = false;
    active.scanTime = 1000; // low-freq scan
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &active);
    active.scanType = NORMAL_SCAN;
    active.scanTime = 1000;
    active.migPeriod = 5000;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&active));
    g_pageSizeNormal = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessParam param = {};
    param.pid = 1234;
    param.scanType = NORMAL_SCAN;
    param.count = 1;
    param.numaParam[0].nid = 4;
    param.numaParam[0].memSize = 3 * GIB / KIB; // new target: 3GB (increased)
    param.numaParam[0].ratio = 50;
    param.numaParam[0].migrateMode = MIG_MEMSIZE_MODE;

    ProcessManageCandidate candidate = {};

    MOCKER(DetectPidType).stubs().will(returnValue(0));
    MOCKER(GetProcessAttr).stubs().will(returnValue(&active));
    MOCKER(ConfigureMigrationTargetsWithCapacityPolicy).stubs().will(invoke(SetIncreasedMemSizeForTest));

    int ret = PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate);
    EXPECT_EQ(0, ret);
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_FALSE(candidate.prepared->isFirstScan);
    EXPECT_EQ(1000u, candidate.prepared->scanTime);
    EXPECT_EQ(5000u, candidate.prepared->migPeriod);

    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

/* Decreasing the migration target preserves the current PID periods. */
TEST_F(ManageTest, TestPrepareProcessManageCandidateMemSizeDecreaseKeepsNormalScan)
{
    ProcessAttr active = {};
    active.pid = 1234;
    active.remoteNumaCnt = 1;
    active.migrateParam[0].nid = 4;
    active.migrateParam[0].memSize = 3 * GIB / KIB; // old target: 3GB
    active.isFirstScan = false;
    active.scanTime = 1000;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &active);
    active.scanType = NORMAL_SCAN;
    active.scanTime = 1000;
    active.migPeriod = 5000;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&active));
    g_pageSizeNormal = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessParam param = {};
    param.pid = 1234;
    param.scanType = NORMAL_SCAN;
    param.count = 1;
    param.numaParam[0].nid = 4;
    param.numaParam[0].memSize = 1 * GIB / KIB; // new target: 1GB (decreased)
    param.numaParam[0].ratio = 25;
    param.numaParam[0].migrateMode = MIG_MEMSIZE_MODE;

    ProcessManageCandidate candidate = {};

    MOCKER(DetectPidType).stubs().will(returnValue(0));
    MOCKER(GetProcessAttr).stubs().will(returnValue(&active));
    MOCKER(ConfigureMigrationTargetsWithCapacityPolicy).stubs().will(invoke(SetDecreasedMemSizeForTest));

    int ret = PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate);
    EXPECT_EQ(0, ret);
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_FALSE(candidate.prepared->isFirstScan); // memSize shrank -> no high-freq scan
    EXPECT_EQ(1000u, candidate.prepared->scanTime);
    EXPECT_EQ(5000u, candidate.prepared->migPeriod);

    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

/* An unchanged migration target preserves the current PID periods. */
TEST_F(ManageTest, TestPrepareProcessManageCandidateMemSizeUnchangedKeepsNormalScan)
{
    ProcessAttr active = {};
    active.pid = 1234;
    active.remoteNumaCnt = 1;
    active.migrateParam[0].nid = 4;
    active.migrateParam[0].memSize = 2 * GIB / KIB; // old target: 2GB
    active.isFirstScan = false;
    active.scanTime = 1000;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &active);
    active.scanType = NORMAL_SCAN;
    active.scanTime = 1000;
    active.migPeriod = 5000;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&active));
    g_pageSizeNormal = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessParam param = {};
    param.pid = 1234;
    param.scanType = NORMAL_SCAN;
    param.count = 1;
    param.numaParam[0].nid = 4;
    param.numaParam[0].memSize = 2 * GIB / KIB; // new target: 2GB (unchanged)
    param.numaParam[0].ratio = 50;
    param.numaParam[0].migrateMode = MIG_MEMSIZE_MODE;

    ProcessManageCandidate candidate = {};

    MOCKER(DetectPidType).stubs().will(returnValue(0));
    MOCKER(GetProcessAttr).stubs().will(returnValue(&active));
    MOCKER(ConfigureMigrationTargetsWithCapacityPolicy).stubs().will(invoke(SetUnchangedMemSizeForTest));

    int ret = PrepareProcessManageCandidate(&param, PROCESS_TYPE, &candidate);
    EXPECT_EQ(0, ret);
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_FALSE(candidate.prepared->isFirstScan); // memSize unchanged -> no high-freq scan
    EXPECT_EQ(1000u, candidate.prepared->scanTime);
    EXPECT_EQ(5000u, candidate.prepared->migPeriod);

    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

/*
 * Test PrepareProcessManageCandidate: memSize increase in 2M (huge) mode
 * must NOT trigger high-frequency scan reset.
 * The memSize-increase scanTime reset is limited to 4K (normal) mode only.
 */
TEST_F(ManageTest, TestPrepareProcessManageCandidateMemSizeIncreaseHugeModeNoReset)
{
    ProcessAttr active = {};
    active.pid = 1234;
    active.remoteNumaCnt = 1;
    active.migrateParam[0].nid = 4;
    active.migrateParam[0].memSize = 1 * GIB / KIB; // old target: 1GB
    active.isFirstScan = false;
    active.scanTime = 1000; // low-freq scan
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &active);
    active.scanType = NORMAL_SCAN;
    active.scanTime = 1000;
    active.migPeriod = 5000;
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&active));
    g_pageSizeNormal = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_2M; // 2M mode

    ProcessParam param = {};
    param.pid = 1234;
    param.scanType = NORMAL_SCAN;
    param.count = 1;
    param.numaParam[0].nid = 4;
    param.numaParam[0].memSize = 3 * GIB / KIB; // new target: 3GB (increased)
    param.numaParam[0].ratio = 50;
    param.numaParam[0].migrateMode = MIG_MEMSIZE_MODE;

    ProcessManageCandidate candidate = {};

    MOCKER(DetectPidType).stubs().will(returnValue(0));
    MOCKER(GetProcessAttr).stubs().will(returnValue(&active));
    MOCKER(ConfigureMigrationTargetsWithCapacityPolicy).stubs().will(invoke(SetIncreasedMemSizeForTest));

    int ret = PrepareProcessManageCandidate(&param, VM_TYPE, &candidate);
    EXPECT_EQ(0, ret);
    ASSERT_NE(nullptr, candidate.prepared);
    EXPECT_FALSE(candidate.prepared->isFirstScan); // 2M mode -> no high-freq scan reset
    EXPECT_EQ(1000u, candidate.prepared->scanTime);
    EXPECT_EQ(5000u, candidate.prepared->migPeriod);

    DiscardProcessManageCandidate(&candidate);
    FreeProcessAttrArrays(&active);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

/*
 * Test RecallPagesFromRemote: Recall from multi-local NUMA in reverse order
 * Scenario: NUMA0 has 2GB, NUMA1 has 1GB on remote, recall 2GB
 * Expected: Recall from NUMA1 first (1GB), then from NUMA0 (1GB), remaining: NUMA0 has 1GB
 */
TEST_F(ManageTest, TestRecallPagesFromRemote_MultiLocalNuma)
{
    g_processManager.nrLocalNuma = 4;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessAttr attr = {};
    attr.pid = 1234;
    /* InAttrL1 为 static inline 直接展开，mock 无效，必须用真实位图标注 L1 节点 0/1 */
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000011); // L1: NUMA 0 and NUMA 1

    // Setup existing allocation: NUMA0->2GB, NUMA1->1GB on remote NUMA 4
    uint64_t pagesNuma0 = KBToPages(2 * GIB / KIB, PAGESIZE_4K);
    uint64_t pagesNuma1 = KBToPages(1 * GIB / KIB, PAGESIZE_4K);
    NM_AT(attr.strategyAttr.memSize, 0, 4) = pagesNuma0 * (PAGESIZE_4K / KIB); // NUMA0: 2GB
    NM_AT(attr.strategyAttr.memSize, 1, 4) = pagesNuma1 * (PAGESIZE_4K / KIB); // NUMA1: 1GB

    uint64_t pagesPerNuma[SMAP_MAX_NUMNODES] = {0};
    pagesPerNuma[0] = KBToPages(1 * GIB / KIB, PAGESIZE_4K);
    pagesPerNuma[1] = KBToPages(1 * GIB / KIB, PAGESIZE_4K);

    // Recall 2GB: should recall from NUMA1 first (reverse order), then NUMA0
    uint64_t pagesToRecall = KBToPages(2 * GIB / KIB, PAGESIZE_4K);

    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(InAttrL1).stubs().will(returnValue(true));

    RecallPagesFromRemote(&attr, 4, pagesToRecall);

    // After recall: NUMA1 should have 0, NUMA0 should have 1GB (2GB - 1GB)
    uint64_t expectedNuma0Pages = KBToPages(1 * GIB / KIB, PAGESIZE_4K);
    uint64_t expectedNuma0MemSize = expectedNuma0Pages * (PAGESIZE_4K / KIB);
    EXPECT_EQ(expectedNuma0MemSize, NM_AT(attr.strategyAttr.memSize, 0, 4));
    EXPECT_EQ(0, NM_AT(attr.strategyAttr.memSize, 1, 4));
    FreeProcessAttrArrays(&attr);
}

/*
 * Test MigratePagesToRemote: Forward allocation order
 * Scenario: NUMA0 has 3GB, NUMA1 has 2GB, migrate 4GB
 * Expected: Allocate from NUMA0 first (3GB), then NUMA1 (1GB)
 */
TEST_F(ManageTest, TestMigratePagesToRemote_MultiLocalNuma)
{
    g_processManager.nrLocalNuma = 4;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    ProcessAttr attr = {};
    attr.pid = 1234;
    /* InAttrL1 为 static inline 直接展开，mock 无效，必须用真实位图标注 L1 节点 0/1 */

    uint64_t pagesPerNuma[SMAP_MAX_NUMNODES] = {0};
    pagesPerNuma[0] = KBToPages(3 * GIB / KIB, PAGESIZE_4K); // NUMA0: 3GB
    pagesPerNuma[1] = KBToPages(2 * GIB / KIB, PAGESIZE_4K); // NUMA1: 2GB

    uint64_t pagesToMigrate = KBToPages(4 * GIB / KIB, PAGESIZE_4K); // Migrate 4GB

    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    MOCKER(InAttrL1).stubs().will(returnValue(true));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000011); // L1: NUMA 0 and NUMA 1

    MigratePagesToRemote(&attr, 4, pagesPerNuma, pagesToMigrate);

    // After migration: NUMA0 should have 3GB, NUMA1 should have 1GB
    uint64_t expectedNuma0Pages = KBToPages(3 * GIB / KIB, PAGESIZE_4K);
    uint64_t expectedNuma1Pages = KBToPages(1 * GIB / KIB, PAGESIZE_4K);
    uint64_t expectedNuma0MemSize = expectedNuma0Pages * (PAGESIZE_4K / KIB);
    uint64_t expectedNuma1MemSize = expectedNuma1Pages * (PAGESIZE_4K / KIB);
    EXPECT_EQ(expectedNuma0MemSize, NM_AT(attr.strategyAttr.memSize, 0, 4));
    EXPECT_EQ(expectedNuma1MemSize, NM_AT(attr.strategyAttr.memSize, 1, 4));
    FreeProcessAttrArrays(&attr);
}

extern "C" uint32_t g_pageSizeNormal;

TEST_F(ManageTest, TestHugePageToKB)
{
    g_pageSizeHuge = PAGESIZE_2M;
    uint64_t ret;

    ret = HugePageToKB(0);
    EXPECT_EQ((uint64_t)0, ret);

    ret = HugePageToKB(1);
    EXPECT_EQ((uint64_t)2048, ret); // 2MB = 2048KB

    ret = HugePageToKB(5);
    EXPECT_EQ((uint64_t)10240, ret); // 5 * 2048 = 10240KB
}

TEST_F(ManageTest, TestNormalPageToKB)
{
    g_pageSizeNormal = PAGESIZE_4K;
    uint64_t ret;

    ret = NormalPageToKB(0);
    EXPECT_EQ((uint64_t)0, ret);

    ret = NormalPageToKB(1);
    EXPECT_EQ((uint64_t)4, ret); // 4KB page → 4KB

    ret = NormalPageToKB(256);
    EXPECT_EQ((uint64_t)1024, ret); // 256 * 4 = 1024KB
}

TEST_F(ManageTest, TestKBToPageNormal)
{
    g_pageSizeNormal = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    uint64_t ret = KBToPage(0);
    EXPECT_EQ((uint64_t)0, ret);

    ret = KBToPage(4);
    EXPECT_EQ((uint64_t)1, ret); // 4KB memory → 1 normal page

    ret = KBToPage(1024);
    EXPECT_EQ((uint64_t)256, ret); // 1024KB / 4KB = 256 pages
}

TEST_F(ManageTest, TestKBToPageHuge)
{
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_2M;

    uint64_t ret = KBToPage(0);
    EXPECT_EQ((uint64_t)0, ret);

    ret = KBToPage(2048);
    EXPECT_EQ((uint64_t)1, ret); // 2048KB → 1 huge page

    ret = KBToPage(4096);
    EXPECT_EQ((uint64_t)2, ret); // 4096KB / 2048KB = 2 huge pages
}

TEST_F(ManageTest, TestPageToKBNormal)
{
    g_pageSizeNormal = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_4K;

    uint64_t ret = PageToKB(0);
    EXPECT_EQ((uint64_t)0, ret);

    ret = PageToKB(1);
    EXPECT_EQ((uint64_t)4, ret); // 1 normal page = 4KB

    ret = PageToKB(256);
    EXPECT_EQ((uint64_t)1024, ret); // 256 * 4KB = 1024KB
}

TEST_F(ManageTest, TestPageToKBHuge)
{
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_2M;

    uint64_t ret = PageToKB(0);
    EXPECT_EQ((uint64_t)0, ret);

    ret = PageToKB(1);
    EXPECT_EQ((uint64_t)2048, ret); // 1 huge page = 2048KB

    ret = PageToKB(5);
    EXPECT_EQ((uint64_t)10240, ret); // 5 * 2048KB = 10240KB
}

extern "C" void AllocBorrowPagesForMemsize(ProcessAttr *attr,
                                           uint32_t *availPrivatePages,
                                           uint32_t availSharedPages[SMAP_MAX_NUMNODES]);

TEST_F(ManageTest, TestAllocBorrowPagesForMemsizeInvalidNidLow)
{
    g_pageSizeNormal = PAGESIZE_4K;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.migrateParam[0].nid = -1; // destNid < 0, triggers early return
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));

    uint32_t availPrivatePages[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES] = {0};
    uint32_t availSharedPages[SMAP_MAX_NUMNODES] = {0};

    // Should return early without crash or modification
    AllocBorrowPagesForMemsize(&attr, &availPrivatePages[0][0], availSharedPages);
    EXPECT_EQ((uint64_t)0, NM_AT(attr.strategyAttr.memSize, 0, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestAllocBorrowPagesForMemsizeInvalidNidHigh)
{
    g_pageSizeNormal = PAGESIZE_4K;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.migrateParam[0].nid = SMAP_MAX_NUMNODES; // destNid >= SMAP_MAX_NUMNODES, triggers early return
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));

    uint32_t availPrivatePages[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES] = {0};
    uint32_t availSharedPages[SMAP_MAX_NUMNODES] = {0};

    AllocBorrowPagesForMemsize(&attr, &availPrivatePages[0][0], availSharedPages);
    EXPECT_EQ((uint64_t)0, NM_AT(attr.strategyAttr.memSize, 0, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestAllocBorrowPagesForMemsizeNoLocalNuma)
{
    g_pageSizeNormal = PAGESIZE_4K;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.migrateParam[0].nid = 4;       // Remote NUMA 4 (absolute nid)
    attr.migrateParam[0].memSize = 400; // 400KB → 100 pages (4K)
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0);        // No local NUMA set

    uint32_t availPrivatePages[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES] = {0};
    availPrivatePages[0][4] = 100;
    uint32_t availSharedPages[SMAP_MAX_NUMNODES] = {0};

    AllocBorrowPagesForMemsize(&attr, &availPrivatePages[0][0], availSharedPages);

    // All local NUMAs skipped, nothing allocated
    EXPECT_EQ((uint64_t)0, NM_AT(attr.strategyAttr.memSize, 0, 4));
    EXPECT_EQ((uint32_t)100, availPrivatePages[0][4]);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestAllocBorrowPagesForMemsizePrivateOnly)
{
    g_pageSizeNormal = PAGESIZE_4K;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.migrateParam[0].nid = 4;         // remote NUMA 4 (absolute nid)
    attr.migrateParam[0].memSize = 400;   // 400KB → 100 pages (4K)
    attr.strategyAttr.nrPagesPerLocalNuma[0] = 200;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000001); // L1: node 0

    uint32_t availPrivatePages[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES] = {0};
    availPrivatePages[0][4] = 150; // More than memSize needs
    uint32_t availSharedPages[SMAP_MAX_NUMNODES] = {0};

    AllocBorrowPagesForMemsize(&attr, &availPrivatePages[0][0], availSharedPages);

    // nrLeft=100, nrUsed=MIN(200,150)=150, nrLeft(100) < nrUsed(150)
    // So: availPrivatePages[0][4] -= 100 → 50, memSize[0][4] = PageToKB(100) = 400
    EXPECT_EQ((uint32_t)50, availPrivatePages[0][4]);
    EXPECT_EQ((uint64_t)400, NM_AT(attr.strategyAttr.memSize, 0, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestAllocBorrowPagesForMemsizePrivateAndShared)
{
    g_pageSizeNormal = PAGESIZE_4K;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.migrateParam[0].nid = 4;         // remote NUMA 4 (absolute nid)
    attr.migrateParam[0].memSize = 1000;  // 1000KB → 250 pages (4K)
    attr.strategyAttr.nrPagesPerLocalNuma[0] = 300;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000001); // L1: node 0

    uint32_t availPrivatePages[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES] = {0};
    availPrivatePages[0][4] = 100; // Private insufficient
    uint32_t availSharedPages[SMAP_MAX_NUMNODES] = {0};
    availSharedPages[4] = 200;

    AllocBorrowPagesForMemsize(&attr, &availPrivatePages[0][0], availSharedPages);

    // Step 1 - Private: nrPages=300, nrUsed=MIN(300,100)=100
    //   nrLeft(250)>=nrUsed(100): nrLeft=150, availPrivatePages[0][4]=0, memSize=PageToKB(100)=400
    // Step 2 - Shared: nrPages=200, nrUsed=MIN(200,200)=200
    //   nrLeft(150)<nrUsed(200): availSharedPages[4]-=150→50, memSize+=PageToKB(150)=1000
    EXPECT_EQ((uint32_t)0, availPrivatePages[0][4]);
    EXPECT_EQ((uint32_t)50, availSharedPages[4]);
    EXPECT_EQ((uint64_t)1000, NM_AT(attr.strategyAttr.memSize, 0, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestAllocBorrowPagesForMemsizeSkipNonLocal)
{
    g_pageSizeNormal = PAGESIZE_4K;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.migrateParam[0].nid = 5;         // remote NUMA 5 (absolute nid)
    attr.migrateParam[0].memSize = 400;   // 100 pages
    attr.strategyAttr.nrPagesPerLocalNuma[0] = 200;
    attr.strategyAttr.nrPagesPerLocalNuma[1] = 200;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000010); // L1: node 1 only (not node 0)

    uint32_t availPrivatePages[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES] = {0};
    availPrivatePages[1][5] = 200;
    uint32_t availSharedPages[SMAP_MAX_NUMNODES] = {0};

    AllocBorrowPagesForMemsize(&attr, &availPrivatePages[0][0], availSharedPages);

    // i=0: InAttrL1(attr,0)=false → memSize[0][5]=0
    // i=1: InAttrL1(attr,1)=true → nrLeft=100, nrUsed=MIN(200,200)=200
    //   nrLeft(100)<nrUsed(200): availPrivatePages[1][5]-=100→100, memSize[1][5]=PageToKB(100)=400
    EXPECT_EQ((uint64_t)0, NM_AT(attr.strategyAttr.memSize, 0, 5));
    EXPECT_EQ((uint64_t)400, NM_AT(attr.strategyAttr.memSize, 1, 5));
    EXPECT_EQ((uint32_t)100, availPrivatePages[1][5]);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestAllocBorrowPagesForMemsizeHugePage)
{
    g_pageSizeHuge = PAGESIZE_2M;
    g_pageSizeNormal = PAGESIZE_4K;
    g_processManager.tracking.pageSize = PAGESIZE_2M; // Huge mode
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.migrateParam[0].nid = 4;         // remote NUMA 4 (absolute nid)
    attr.migrateParam[0].memSize = 2048;  // 2048KB = 1 huge page worth
    attr.strategyAttr.nrPagesPerLocalNuma[0] = 10;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.numaAttr.numaNodes = BmFromWord(0b00000001); // L1: node 0

    uint32_t availPrivatePages[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES] = {0};
    availPrivatePages[0][4] = 5;
    uint32_t availSharedPages[SMAP_MAX_NUMNODES] = {0};

    AllocBorrowPagesForMemsize(&attr, &availPrivatePages[0][0], availSharedPages);

    // KBToPage(2048) in huge mode = 2048 / 2048 = 1 page (floor division)
    // nrLeft=1, nrPages=10, nrUsed=MIN(10,5)=5
    // nrLeft(1)<nrUsed(5): availPrivatePages[0][4]-=1→4, memSize[0][4]=PageToKB(1)=2048
    EXPECT_EQ((uint32_t)4, availPrivatePages[0][4]);
    EXPECT_EQ((uint64_t)2048, NM_AT(attr.strategyAttr.memSize, 0, 4));
    FreeProcessAttrArrays(&attr);
}

extern "C" void CalibratePairAccount(ProcessAttr *attr);

TEST_F(ManageTest, TestCalibratePairAccountNoChange)
{
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 100;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) = 50;
    attr.walkPage.nrPages[4] = 150; // remotePages(150) == wp->nrPages[4](150), skip

    CalibratePairAccount(&attr);

    // No change: values stay as-is
    EXPECT_EQ((uint32_t)100, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ((uint32_t)50, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalibratePairAccountSingleLocal)
{
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 100;
    attr.walkPage.nrPages[4] = 50; // actual pages dropped from 100 to 50

    CalibratePairAccount(&attr);

    // arrLen=1, last(only) gets nrLeft=50
    EXPECT_EQ((uint32_t)50, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalibratePairAccountMultiLocal)
{
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    // Two local NUMAs contribute to remote NUMA 4 (absolute nid)
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 100;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) = 100;
    attr.walkPage.nrPages[4] = 150; // actual dropped from 200 to 150

    CalibratePairAccount(&attr);

    // remotePages=200, arr=[0,1], nrLeft=150
    // i=0: ratio=100/200=0.5, nrChunk=150*0.5=75, nrLeft=75
    // i=1 (last): gets nrLeft=75
    EXPECT_EQ((uint32_t)75, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ((uint32_t)75, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalibratePairAccountSkipZeroEntries)
{
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    // Local NUMA 0 has 0 entries — excluded from arr[]
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 0;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) = 100;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4) = 100;
    attr.walkPage.nrPages[4] = 300; // actual increased from 200 to 300

    CalibratePairAccount(&attr);

    // remotePages=200, arr=[1,2], nrLeft=300
    // i=0 (arr[0]=1): ratio=100/200=0.5, nrChunk=300*0.5=150, nrLeft=150
    // i=1 (arr[1]=2, last): gets nrLeft=150
    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4)); // unchanged (was 0)
    EXPECT_EQ((uint32_t)150, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    EXPECT_EQ((uint32_t)150, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalibratePairAccountMultiRemote)
{
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    // remote nid 4: remotePages=100, actual=100 → skip
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 100;
    attr.walkPage.nrPages[4] = 100;
    // remote nid 5: remotePages=200, actual=100 → calibrate
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 5) = 200;
    attr.walkPage.nrPages[5] = 100;

    CalibratePairAccount(&attr);

    // remote nid 4: unchanged (remotePages==actual)
    EXPECT_EQ((uint32_t)100, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    // remote nid 5: arrLen=1, last gets nrLeft=100
    EXPECT_EQ((uint32_t)100, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 5));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalibratePairAccountToZero)
{
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 100;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) = 50;
    attr.walkPage.nrPages[4] = 0; // all pages gone from remote NUMA 4

    CalibratePairAccount(&attr);

    // remotePages=150, arr=[0,1], nrLeft=0
    // i=0: ratio=100/150≈0.667, nrChunk=0*0.667=0, nrLeft=0
    // i=1 (last): gets nrLeft=0
    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalibratePairAccountThreeLocals)
{
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    // Three local NUMAs with different proportions
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 10; // 10%
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) = 30; // 30%
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4) = 60; // 60%
    attr.walkPage.nrPages[4] = 200;                         // actual doubled from 100 to 200

    CalibratePairAccount(&attr);

    // remotePages=100, arr=[0,1,2], nrLeft=200
    // i=0 (arr[0]=0): ratio=10/100=0.1, nrChunk=200*0.1=20, nrLeft=180
    // i=1 (arr[1]=1): ratio=30/100=0.3, nrChunk=200*0.3=60, nrLeft=120
    // i=2 (arr[2]=2, last): gets nrLeft=120
    EXPECT_EQ((uint32_t)20, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ((uint32_t)60, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    EXPECT_EQ((uint32_t)120, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalibratePairAccountStableRemainderOrder)
{
    g_processManager.nrLocalNuma = 4;

    ProcessAttr attr = {};
    attr.pid = 1234;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) = 1;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) = 1;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4) = 1;
    attr.walkPage.nrPages[4] = 2;

    CalibratePairAccount(&attr);

    EXPECT_EQ((uint32_t)1, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ((uint32_t)1, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4));
    EXPECT_EQ((uint32_t)2, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) +
                               NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) +
                               NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestCalibratePairAccountRebuildsByManagedResidentPages)
{
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 0, 4) = 0;
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 1, 4) = 0;
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 2, 4) = 0;
    g_processManager.remoteNumaInfo.sharedSize[4] = 0;

    ProcessAttr attr = {};
    attr.pid = 1234;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1) | BIT(2);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.walkPage.nrPages[0] = 1;
    attr.walkPage.nrPages[1] = 2;
    attr.walkPage.nrPages[4] = 5;

    CalibratePairAccount(&attr);

    EXPECT_EQ((uint32_t)2, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ((uint32_t)3, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4));
    EXPECT_EQ(BIT(0) | BIT(1), attr.managedLocalState.accountLocalMask[4]);
    FreeProcessAttrArrays(&attr);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

TEST_F(ManageTest, TestCalibratePairAccountEvenlyRebuildsWithoutLocalPages)
{
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 0, 4) = 0;
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 2, 4) = 0;
    g_processManager.remoteNumaInfo.sharedSize[4] = 0;

    ProcessAttr attr = {};
    attr.pid = 1234;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(2);
    attr.walkPage.nrPages[4] = 5;

    CalibratePairAccount(&attr);

    EXPECT_EQ((uint32_t)3, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    EXPECT_EQ((uint32_t)2, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4));
    EXPECT_EQ((uint32_t)5, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4) +
                               NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4) +
                               NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4));
    FreeProcessAttrArrays(&attr);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

TEST_F(ManageTest, TestCalibratePairAccountKeepsActualPagesAfterCapacityRemoved)
{
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 3, 4) = 0;
    g_processManager.remoteNumaInfo.sharedSize[4] = 0;

    ProcessAttr attr = {};
    attr.pid = 1234;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.managedLocalState.managedLocalMask = BIT(3);
    attr.walkPage.nrPages[4] = 7;

    CalibratePairAccount(&attr);

    EXPECT_EQ((uint32_t)7, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 3, 4));
    EXPECT_EQ(BIT(3), attr.managedLocalState.accountLocalMask[4]);
    FreeProcessAttrArrays(&attr);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

TEST_F(ManageTest, TestCalibratePairAccountUsesEligibleCapacityPair)
{
    g_processManager.nrLocalNuma = 4;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 0, 4) = 0;
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 1, 4) = 128;
    NM_AT(g_processManager.remoteNumaInfo.privateSize, 2, 4) = 0;
    g_processManager.remoteNumaInfo.sharedSize[4] = 0;

    ProcessAttr attr = {};
    attr.pid = 1234;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1) | BIT(2);
    attr.walkPage.nrPages[4] = 6;

    CalibratePairAccount(&attr);

    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 4));
    EXPECT_EQ((uint32_t)6, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 4));
    EXPECT_EQ((uint32_t)0, NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 2, 4));
    EXPECT_EQ(BIT(1), attr.managedLocalState.accountLocalMask[4]);
    FreeProcessAttrArrays(&attr);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
}

struct PairRequestResult {
    int ret;
    PairTarget targets[OLD_LOCAL_NUMA_NUM * OLD_REMOTE_NUMA_NUM];
    PairRequestSummary summary;
    size_t targetCnt;

    uint32_t Find(int localNid, int remoteNid) const
    {
        for (size_t i = 0; i < targetCnt; i++) {
            if (targets[i].localNid == localNid && targets[i].remoteNid == remoteNid) {
                return targets[i].requestedPages;
            }
        }
        return 0;
    }

    uint64_t RemoteTotal(int remoteNid) const
    {
        uint64_t total = 0;
        for (size_t i = 0; i < targetCnt; i++) {
            if (targets[i].remoteNid == remoteNid) {
                total += targets[i].requestedPages;
            }
        }
        return total;
    }

    uint64_t LocalTotal(int localNid) const
    {
        uint64_t total = 0;
        for (size_t i = 0; i < targetCnt; i++) {
            if (targets[i].localNid == localNid) {
                total += targets[i].requestedPages;
            }
        }
        return total;
    }
};

static PairRequestResult RunBuildPairRequestedTargets(const ProcessAttr &attr, const PairRequestContext &context)
{
    PairRequestResult result = {};
    result.ret = BuildPairRequestedTargets(&attr, &context, result.targets, OLD_LOCAL_NUMA_NUM * OLD_REMOTE_NUMA_NUM,
                                           &result.targetCnt, &result.summary);
    return result;
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsRatioOneByOne)
{
    ProcessAttr attr = {};
    attr.pid = 100;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {1, 50, 0};
    attr.managedLocalState.managedLocalMask = BIT(0);
    attr.managedLocalState.residentLocalMask = BIT(0);
    attr.managedLocalState.accountLocalMask[1] = BIT(0);
    attr.walkPage.nrPages[0] = 80;
    attr.walkPage.nrPages[1] = 20;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 20;

    PairRequestContext context = {};
    context.nrLocalNuma = 1;
    context.pageSizeKB = 4;
    context.capacityLocalMask[1] = BIT(0);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(100U, result.summary.managedTotalPages);
    EXPECT_EQ(50U, result.summary.requestedRemotePages[1]);
    EXPECT_EQ(50U, result.summary.effectiveRemotePages[1]);
    ASSERT_EQ(1U, result.targetCnt);
    EXPECT_EQ(100, result.targets[0].pid);
    EXPECT_EQ(0, result.targets[0].localNid);
    EXPECT_EQ(1, result.targets[0].remoteNid);
    EXPECT_EQ(50U, result.targets[0].requestedPages);
    EXPECT_EQ(0U, result.targets[0].targetPages);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsMemsizeOneByOne)
{
    ProcessAttr attr = {};
    attr.pid = 107;
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {1, 0, 160};
    attr.managedLocalState.managedLocalMask = BIT(0);
    attr.managedLocalState.residentLocalMask = BIT(0);
    attr.managedLocalState.accountLocalMask[1] = BIT(0);
    attr.walkPage.nrPages[0] = 80;
    attr.walkPage.nrPages[1] = 20;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 20;

    PairRequestContext context = {};
    context.nrLocalNuma = 1;
    context.pageSizeKB = 4;
    context.capacityLocalMask[1] = BIT(0);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(40U, result.summary.requestedRemotePages[1]);
    EXPECT_EQ(40U, result.summary.effectiveRemotePages[1]);
    EXPECT_EQ(40U, result.Find(0, 1));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsMemsizeTwoByOne)
{
    ProcessAttr attr = {};
    attr.pid = 101;
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {2, 0, 320};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.accountLocalMask[2] = BIT(0) | BIT(1);
    attr.walkPage.nrPages[0] = 40;
    attr.walkPage.nrPages[1] = 60;
    attr.walkPage.nrPages[2] = 30;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 10;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 2) = 20;

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(130U, result.summary.managedTotalPages);
    EXPECT_EQ(80U, result.summary.requestedRemotePages[2]);
    EXPECT_EQ(80U, result.summary.effectiveRemotePages[2]);
    EXPECT_EQ(30U, result.Find(0, 2));
    EXPECT_EQ(50U, result.Find(1, 2));
    EXPECT_EQ(80U, result.RemoteTotal(2));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsRatioTwoByOne)
{
    ProcessAttr attr = {};
    attr.pid = 108;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {2, 50, 0};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.accountLocalMask[2] = BIT(0) | BIT(1);
    attr.walkPage.nrPages[0] = 40;
    attr.walkPage.nrPages[1] = 60;
    attr.walkPage.nrPages[2] = 30;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 10;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 2) = 20;

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(65U, result.summary.requestedRemotePages[2]);
    EXPECT_EQ(65U, result.summary.effectiveRemotePages[2]);
    EXPECT_EQ(24U, result.Find(0, 2));
    EXPECT_EQ(41U, result.Find(1, 2));
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsRatioTwoByTwo)
{
    ProcessAttr attr = {};
    attr.pid = 102;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 2;
    attr.targetConfig.targets[0] = {2, 50, 0};
    attr.targetConfig.targets[1] = {3, 25, 0};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.accountLocalMask[2] = BIT(0);
    attr.managedLocalState.accountLocalMask[3] = BIT(1);
    attr.walkPage.nrPages[0] = 60;
    attr.walkPage.nrPages[1] = 40;
    attr.walkPage.nrPages[2] = 20;
    attr.walkPage.nrPages[3] = 10;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 20;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 3) = 10;

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    context.capacityLocalMask[3] = BIT(0) | BIT(1);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(130U, result.summary.managedTotalPages);
    EXPECT_EQ(65U, result.summary.requestedRemotePages[2]);
    EXPECT_EQ(32U, result.summary.requestedRemotePages[3]);
    EXPECT_EQ(65U, result.RemoteTotal(2));
    EXPECT_EQ(32U, result.RemoteTotal(3));
    EXPECT_EQ(47U, result.Find(0, 2));
    EXPECT_EQ(18U, result.Find(1, 2));
    EXPECT_EQ(14U, result.Find(0, 3));
    EXPECT_EQ(18U, result.Find(1, 3));
    EXPECT_LE(result.LocalTotal(0), 80U);
    EXPECT_LE(result.LocalTotal(1), 50U);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsReroutesAsymmetricCandidates)
{
    ProcessAttr attr = {};
    attr.pid = 111;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 2;
    attr.targetConfig.targets[0] = {2, 50, 0};
    attr.targetConfig.targets[1] = {3, 50, 0};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.walkPage.nrPages[0] = 100;
    attr.walkPage.nrPages[1] = 100;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    context.capacityLocalMask[3] = BIT(0);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(100U, result.summary.effectiveRemotePages[2]);
    EXPECT_EQ(100U, result.summary.effectiveRemotePages[3]);
    EXPECT_EQ(100U, result.RemoteTotal(2));
    EXPECT_EQ(100U, result.RemoteTotal(3));
    EXPECT_EQ(0U, result.Find(0, 2));
    EXPECT_EQ(100U, result.Find(1, 2));
    EXPECT_EQ(100U, result.Find(0, 3));
    EXPECT_EQ(0U, result.Find(1, 3));
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsMemsizeTwoByTwoScales)
{
    ProcessAttr attr = {};
    attr.pid = 103;
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 2;
    attr.targetConfig.targets[0] = {2, 0, 320};
    attr.targetConfig.targets[1] = {3, 0, 320};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.accountLocalMask[2] = BIT(0);
    attr.walkPage.nrPages[0] = 40;
    attr.walkPage.nrPages[1] = 40;
    attr.walkPage.nrPages[2] = 20;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 20;

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    context.capacityLocalMask[3] = BIT(0) | BIT(1);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(100U, result.summary.managedTotalPages);
    EXPECT_EQ(80U, result.summary.requestedRemotePages[2]);
    EXPECT_EQ(80U, result.summary.requestedRemotePages[3]);
    EXPECT_EQ(55U, result.summary.effectiveRemotePages[2]);
    EXPECT_EQ(45U, result.summary.effectiveRemotePages[3]);
    EXPECT_EQ(55U, result.RemoteTotal(2));
    EXPECT_EQ(45U, result.RemoteTotal(3));
    EXPECT_LE(result.LocalTotal(0), 60U);
    EXPECT_LE(result.LocalTotal(1), 40U);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsShrinksExistingPairs)
{
    ProcessAttr attr = {};
    attr.pid = 104;
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {2, 0, 200};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.accountLocalMask[2] = BIT(0) | BIT(1);
    attr.walkPage.nrPages[2] = 100;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 60;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 2) = 40;

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(30U, result.Find(0, 2));
    EXPECT_EQ(20U, result.Find(1, 2));
    EXPECT_EQ(50U, result.RemoteTotal(2));
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsDeletedRemoteEmitsZeroPair)
{
    ProcessAttr attr = {};
    attr.pid = 109;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 0;
    attr.managedLocalState.managedLocalMask = BIT(0);
    attr.managedLocalState.accountLocalMask[1] = BIT(0);
    attr.walkPage.nrPages[1] = 25;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 25;

    PairRequestContext context = {};
    context.nrLocalNuma = 1;
    context.pageSizeKB = 4;
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    ASSERT_EQ(1U, result.targetCnt);
    EXPECT_EQ(0U, result.summary.requestedRemotePages[1]);
    EXPECT_EQ(0U, result.summary.effectiveRemotePages[1]);
    EXPECT_EQ(0U, result.targets[0].requestedPages);
    EXPECT_EQ(0, result.targets[0].localNid);
    EXPECT_EQ(1, result.targets[0].remoteNid);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsNoCapacityKeepsRequest)
{
    ProcessAttr attr = {};
    attr.pid = 110;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {1, 50, 0};
    attr.managedLocalState.managedLocalMask = BIT(0);
    attr.managedLocalState.residentLocalMask = BIT(0);
    attr.managedLocalState.accountLocalMask[1] = BIT(0);
    attr.walkPage.nrPages[0] = 80;
    attr.walkPage.nrPages[1] = 20;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 20;

    PairRequestContext context = {};
    context.nrLocalNuma = 1;
    context.pageSizeKB = 4;
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(50U, result.summary.requestedRemotePages[1]);
    EXPECT_EQ(50U, result.summary.effectiveRemotePages[1]);
    EXPECT_EQ(0U, result.RemoteTotal(1));
    EXPECT_EQ(50U, result.summary.unassignedRequestedPages[1]);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsNewLocalKeepsAccount)
{
    ProcessAttr attr = {};
    attr.pid = 105;
    attr.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {2, 0, 240};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.accountLocalMask[2] = BIT(0);
    attr.walkPage.nrPages[0] = 20;
    attr.walkPage.nrPages[1] = 40;
    attr.walkPage.nrPages[2] = 40;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 40;

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    PairRequestResult first = RunBuildPairRequestedTargets(attr, context);
    PairRequestResult second = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, first.ret);
    ASSERT_EQ(0, second.ret);
    EXPECT_EQ(60U, first.RemoteTotal(2));
    EXPECT_GE(first.Find(0, 2), 40U);
    EXPECT_GT(first.Find(1, 2), 0U);
    ASSERT_EQ(first.targetCnt, second.targetCnt);
    EXPECT_EQ(first.summary.managedTotalPages, second.summary.managedTotalPages);
    for (size_t i = 0; i < first.targetCnt; i++) {
        EXPECT_EQ(first.targets[i].pid, second.targets[i].pid);
        EXPECT_EQ(first.targets[i].localNid, second.targets[i].localNid);
        EXPECT_EQ(first.targets[i].remoteNid, second.targets[i].remoteNid);
        EXPECT_EQ(first.targets[i].requestedPages, second.targets[i].requestedPages);
        EXPECT_EQ(first.targets[i].targetPages, second.targets[i].targetPages);
    }
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsSkipsEmptyLocal)
{
    ProcessAttr attr = {};
    attr.pid = 106;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {2, 50, 0};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0);
    attr.walkPage.nrPages[0] = 40;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(20U, result.Find(0, 2));
    EXPECT_EQ(0U, result.Find(1, 2));
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsUsesConfiguredSourceLocal)
{
    ProcessAttr attr = {};
    attr.pid = 112;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = 1;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {2, 50, 0};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.walkPage.nrPages[0] = 40;
    attr.walkPage.nrPages[1] = 40;
    attr.walkPage.nrPages[2] = 20;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 20;

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(50U, result.summary.effectiveRemotePages[2]);
    EXPECT_EQ(20U, result.Find(0, 2));
    EXPECT_EQ(30U, result.Find(1, 2));
    EXPECT_EQ(0U, result.summary.unassignedRequestedPages[2]);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestBuildPairRequestedTargetsDoesNotBorrowOtherLocal)
{
    ProcessAttr attr = {};
    attr.pid = 113;
    attr.targetConfig.migrateMode = MIG_RATIO_MODE;
    attr.targetConfig.sourceLocalNid = 1;
    attr.targetConfig.count = 1;
    attr.targetConfig.targets[0] = {2, 50, 0};
    attr.managedLocalState.managedLocalMask = BIT(0) | BIT(1);
    attr.managedLocalState.residentLocalMask = BIT(0) | BIT(1);
    attr.walkPage.nrPages[0] = 60;
    attr.walkPage.nrPages[1] = 20;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));

    PairRequestContext context = {};
    context.nrLocalNuma = 2;
    context.pageSizeKB = 4;
    context.capacityLocalMask[2] = BIT(0) | BIT(1);
    PairRequestResult result = RunBuildPairRequestedTargets(attr, context);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(40U, result.summary.effectiveRemotePages[2]);
    EXPECT_EQ(0U, result.Find(0, 2));
    EXPECT_EQ(20U, result.Find(1, 2));
    EXPECT_EQ(20U, result.summary.unassignedRequestedPages[2]);
    FreeProcessAttrArrays(&attr);
}

struct AllPairTargetResult {
    int ret;
    PairTarget targets[32];
    size_t targetCnt;

    uint32_t Requested(pid_t pid, int localNid, int remoteNid) const
    {
        for (size_t i = 0; i < targetCnt; i++) {
            if (targets[i].pid == pid && targets[i].localNid == localNid && targets[i].remoteNid == remoteNid) {
                return targets[i].requestedPages;
            }
        }
        return 0;
    }

    uint32_t Target(pid_t pid, int localNid, int remoteNid) const
    {
        for (size_t i = 0; i < targetCnt; i++) {
            if (targets[i].pid == pid && targets[i].localNid == localNid && targets[i].remoteNid == remoteNid) {
                return targets[i].targetPages;
            }
        }
        return 0;
    }
};

static void InitPairTargetManager(ProcessManager *manager, int nrLocalNuma)
{
    memset(manager, 0, sizeof(*manager));
    manager->nrLocalNuma = nrLocalNuma;
    manager->tracking.pageSize = PAGESIZE_4K;
    EnvMutexInit(&manager->threadLock);
    EnvMutexInit(&manager->remoteNumaInfo.lock);
    /* 对齐真实运行时时序：privateSize/privateUsedInfo 在内核上报 nrLocalNuma 后
     * 分配（第一维按 nrLocalNuma）；PairTarget 函数族按 GetNrLocalNuma() 遍历，
     * 这里一并 mock，保证数组行数与遍历上界一致 */
    manager->remoteNumaInfo.privateSize =
        (uint64_t *)calloc(NM_COUNT(nrLocalNuma), sizeof(uint64_t));
    manager->remoteNumaInfo.privateUsedInfo =
        (struct RemoteNumaUsedInfo *)calloc(NM_COUNT(nrLocalNuma), sizeof(struct RemoteNumaUsedInfo));
    ASSERT_NE(nullptr, manager->remoteNumaInfo.privateSize);
    ASSERT_NE(nullptr, manager->remoteNumaInfo.privateUsedInfo);
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(nrLocalNuma));
}

static void DestroyPairTargetManager(ProcessManager *manager)
{
    free(manager->remoteNumaInfo.privateSize);
    free(manager->remoteNumaInfo.privateUsedInfo);
    manager->remoteNumaInfo.privateSize = nullptr;
    manager->remoteNumaInfo.privateUsedInfo = nullptr;
    EnvMutexDestroy(&manager->remoteNumaInfo.lock);
    EnvMutexDestroy(&manager->threadLock);
}

static void InitRatioPairProcess(ProcessAttr *attr, pid_t pid, int nrLocalNuma, uint32_t local0Pages,
                                 uint32_t local1Pages, uint32_t ratio)
{
    *attr = {};
    attr->pid = pid;
    attr->scanType = NORMAL_SCAN;
    attr->targetConfig.migrateMode = MIG_RATIO_MODE;
    attr->targetConfig.sourceLocalNid = NUMA_NO_NODE;
    attr->targetConfig.count = 1;
    attr->targetConfig.targets[0] = {nrLocalNuma, ratio, 0};
    attr->walkPage.nrPages[0] = local0Pages;
    attr->walkPage.nrPages[1] = local1Pages;
    if (local0Pages > 0) {
        attr->managedLocalState.managedLocalMask |= BIT(0);
        attr->managedLocalState.residentLocalMask |= BIT(0);
    }
    if (nrLocalNuma > 1 && local1Pages > 0) {
        attr->managedLocalState.managedLocalMask |= BIT(1);
        attr->managedLocalState.residentLocalMask |= BIT(1);
    }
    /* strategyAttr 各账本均为堆数组，须先分配再供 BuildAllPairTargets 读写 */
    ASSERT_EQ(0, InitProcessAttrArrays(attr));
}

static AllPairTargetResult RunBuildAllPairTargets(ProcessManager *manager)
{
    AllPairTargetResult result = {};
    result.ret = BuildAllPairTargets(manager, result.targets, sizeof(result.targets) / sizeof(result.targets[0]),
                                     &result.targetCnt);
    return result;
}

TEST_F(ManageTest, TestBuildAllPairTargetsSyncBypassesRemoteCapacity)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);

    ProcessAttr syncPid;
    ProcessAttr normalPid;
    InitRatioPairProcess(&syncPid, 100, 1, 800, 0, 50);
    InitRatioPairProcess(&normalPid, 200, 1, 800, 0, 50);
    syncPid.ignoreRemoteCapacity = true;
    syncPid.next = &normalPid;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &syncPid);
    PidSlotAdd(&manager, &normalPid);

    AllPairTargetResult result = RunBuildAllPairTargets(&manager);
    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(400U, result.Requested(100, 0, 1));
    EXPECT_EQ(400U, result.Target(100, 0, 1));
    EXPECT_EQ(0U, result.Requested(200, 0, 1));
    EXPECT_EQ(0U, result.Target(200, 0, 1));

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

TEST_F(ManageTest, TestBuildAllPairTargetsPrivateFairAndStable)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;

    ProcessAttr lowPid;
    ProcessAttr middlePid;
    ProcessAttr highPid;
    InitRatioPairProcess(&lowPid, 100, 1, 800, 0, 50);
    InitRatioPairProcess(&middlePid, 200, 1, 800, 0, 50);
    InitRatioPairProcess(&highPid, 300, 1, 800, 0, 50);
    highPid.next = &lowPid;
    lowPid.next = &middlePid;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &highPid);
    PidSlotAdd(&manager, &lowPid);
    PidSlotAdd(&manager, &middlePid);

    AllPairTargetResult first = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(0, first.ret);
    ASSERT_EQ(3U, first.targetCnt);
    EXPECT_EQ(100, first.targets[0].pid);
    EXPECT_EQ(200, first.targets[1].pid);
    EXPECT_EQ(300, first.targets[2].pid);
    EXPECT_EQ(400U, first.Requested(100, 0, 1));
    EXPECT_EQ(86U, first.Target(100, 0, 1));
    EXPECT_EQ(85U, first.Target(200, 0, 1));
    EXPECT_EQ(85U, first.Target(300, 0, 1));

    middlePid.next = &highPid;
    highPid.next = &lowPid;
    lowPid.next = nullptr;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &middlePid);
    PidSlotAdd(&manager, &highPid);
    PidSlotAdd(&manager, &lowPid);
    AllPairTargetResult second = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(first.Target(100, 0, 1), second.Target(100, 0, 1));
    EXPECT_EQ(first.Target(200, 0, 1), second.Target(200, 0, 1));
    EXPECT_EQ(first.Target(300, 0, 1), second.Target(300, 0, 1));
    EXPECT_EQ(0U, manager.remoteNumaInfo.usedInfo[1].used);
    EXPECT_EQ(0U, NM_AT(manager.remoteNumaInfo.privateUsedInfo, 0, 1).used);
    EXPECT_EQ(256U, manager.remoteNumaInfo.usedInfo[1].size);
    EXPECT_TRUE(manager.remoteNumaInfo.usedInfo[1].ifUsedFreshed);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

TEST_F(ManageTest, TestBuildAllPairTargetsSharedAcrossLocalsAndPids)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 2);
    manager.remoteNumaInfo.sharedSize[2] = 2;

    ProcessAttr firstPid;
    ProcessAttr secondPid;
    InitRatioPairProcess(&firstPid, 100, 2, 400, 400, 50);
    InitRatioPairProcess(&secondPid, 200, 2, 400, 400, 50);
    secondPid.next = &firstPid;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &secondPid);
    PidSlotAdd(&manager, &firstPid);

    AllPairTargetResult result = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(0, result.ret);
    ASSERT_EQ(4U, result.targetCnt);
    EXPECT_EQ(200U, result.Requested(100, 0, 2));
    EXPECT_EQ(200U, result.Requested(100, 1, 2));
    EXPECT_EQ(128U, result.Target(100, 0, 2));
    EXPECT_EQ(128U, result.Target(100, 1, 2));
    EXPECT_EQ(128U, result.Target(200, 0, 2));
    EXPECT_EQ(128U, result.Target(200, 1, 2));
    EXPECT_EQ(0U, manager.remoteNumaInfo.usedInfo[2].used);
    EXPECT_EQ(0U, NM_AT(manager.remoteNumaInfo.privateUsedInfo, 0, 2).used);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

TEST_F(ManageTest, TestBuildAllPairTargetsNoModePriority)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    manager.remoteNumaInfo.sharedSize[1] = 2;

    ProcessAttr ratioPid;
    ProcessAttr memsizePid;
    InitRatioPairProcess(&ratioPid, 100, 1, 800, 0, 50);
    InitRatioPairProcess(&memsizePid, 200, 1, 800, 0, 0);
    memsizePid.targetConfig.migrateMode = MIG_MEMSIZE_MODE;
    memsizePid.targetConfig.targets[0].ratio = 0;
    memsizePid.targetConfig.targets[0].memSizeKB = 1600;
    memsizePid.next = &ratioPid;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &memsizePid);
    PidSlotAdd(&manager, &ratioPid);

    AllPairTargetResult result = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(0, result.ret);
    EXPECT_EQ(400U, result.Requested(100, 0, 1));
    EXPECT_EQ(400U, result.Requested(200, 0, 1));
    EXPECT_EQ(256U, result.Target(100, 0, 1));
    EXPECT_EQ(256U, result.Target(200, 0, 1));

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

TEST_F(ManageTest, TestBuildAllPairTargetsPrivateThenShared)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;
    manager.remoteNumaInfo.sharedSize[1] = 1;

    ProcessAttr firstPid;
    ProcessAttr secondPid;
    InitRatioPairProcess(&firstPid, 100, 1, 800, 0, 50);
    InitRatioPairProcess(&secondPid, 200, 1, 800, 0, 50);
    secondPid.next = &firstPid;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &secondPid);
    PidSlotAdd(&manager, &firstPid);

    AllPairTargetResult result = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(0, result.ret);
    EXPECT_EQ(256U, result.Target(100, 0, 1));
    EXPECT_EQ(256U, result.Target(200, 0, 1));
    EXPECT_EQ(0U, NM_AT(manager.remoteNumaInfo.privateUsedInfo, 0, 1).used);
    EXPECT_EQ(0U, manager.remoteNumaInfo.usedInfo[1].used);
    EXPECT_EQ(512U, manager.remoteNumaInfo.usedInfo[1].size);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

TEST_F(ManageTest, TestBuildAllPairTargetsKeepsResidentBaseline)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;

    ProcessAttr residentPid;
    ProcessAttr newPid;
    InitRatioPairProcess(&residentPid, 100, 1, 500, 0, 50);
    residentPid.walkPage.nrPages[1] = 300;
    NM_AT(residentPid.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 300;
    residentPid.managedLocalState.accountLocalMask[1] = BIT(0);
    InitRatioPairProcess(&newPid, 200, 1, 800, 0, 50);
    newPid.next = &residentPid;
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &newPid);
    PidSlotAdd(&manager, &residentPid);

    AllPairTargetResult result = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(0, result.ret);
    EXPECT_EQ(400U, result.Requested(100, 0, 1));
    EXPECT_EQ(256U, result.Target(100, 0, 1));
    EXPECT_EQ(0U, result.Target(200, 0, 1));
    EXPECT_EQ(300U, manager.remoteNumaInfo.usedInfo[1].used);
    EXPECT_EQ(300U, NM_AT(manager.remoteNumaInfo.privateUsedInfo, 0, 1).used);
    EXPECT_EQ(256U, manager.remoteNumaInfo.usedInfo[1].size);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
    FreeProcessAttrArrays(&residentPid);
    FreeProcessAttrArrays(&newPid);
}

TEST_F(ManageTest, TestBuildAllPairTargetsCapacityRecovery)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);

    ProcessAttr attr;
    InitRatioPairProcess(&attr, 100, 1, 80, 0, 50);
    attr.walkPage.nrPages[1] = 20;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 20;
    attr.managedLocalState.accountLocalMask[1] = BIT(0);
    memset(&manager.slots, 0, sizeof(manager.slots)); PidSlotAdd(&manager, &attr);

    AllPairTargetResult noCapacity = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(0, noCapacity.ret);
    EXPECT_EQ(0U, noCapacity.Requested(100, 0, 1));
    EXPECT_EQ(0U, noCapacity.Target(100, 0, 1));
    EXPECT_EQ(20U, manager.remoteNumaInfo.usedInfo[1].used);
    EXPECT_EQ(0U, manager.remoteNumaInfo.usedInfo[1].size);

    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;
    AllPairTargetResult restored = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(0, restored.ret);
    EXPECT_EQ(50U, restored.Requested(100, 0, 1));
    EXPECT_EQ(50U, restored.Target(100, 0, 1));
    EXPECT_EQ(20U, manager.remoteNumaInfo.usedInfo[1].used);
    EXPECT_EQ(256U, manager.remoteNumaInfo.usedInfo[1].size);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

TEST_F(ManageTest, TestBuildAllPairTargetsReroutesRequestFromIneligibleAccount)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 2);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 2) = 2;

    ProcessAttr attr;
    InitRatioPairProcess(&attr, 100, 2, 800, 0, 50);
    attr.managedLocalState.managedLocalMask |= BIT(1);
    attr.managedLocalState.accountLocalMask[2] = BIT(1);
    attr.walkPage.nrPages[2] = 200;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 2) = 200;
    memset(&manager.slots, 0, sizeof(manager.slots)); PidSlotAdd(&manager, &attr);

    AllPairTargetResult result = RunBuildAllPairTargets(&manager);

    ASSERT_EQ(0, result.ret);
    EXPECT_EQ(500U, result.Requested(100, 0, 2));
    EXPECT_EQ(500U, result.Target(100, 0, 2));
    EXPECT_EQ(0U, result.Requested(100, 1, 2));
    EXPECT_EQ(0U, result.Target(100, 1, 2));
    EXPECT_EQ(200U, manager.remoteNumaInfo.usedInfo[2].used);
    EXPECT_EQ(200U, NM_AT(manager.remoteNumaInfo.privateUsedInfo, 1, 2).used);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

TEST_F(ManageTest, TestBuildAllPairTargetsCapacityShrinkAndRestore)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);

    ProcessAttr attr;
    InitRatioPairProcess(&attr, 100, 1, 800, 0, 50);
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &attr);

    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 2;
    AllPairTargetResult full = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(400U, full.Requested(100, 0, 1));
    EXPECT_EQ(400U, full.Target(100, 0, 1));

    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;
    AllPairTargetResult shrunk = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(400U, shrunk.Requested(100, 0, 1));
    EXPECT_EQ(256U, shrunk.Target(100, 0, 1));

    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 2;
    AllPairTargetResult restored = RunBuildAllPairTargets(&manager);
    EXPECT_EQ(400U, restored.Requested(100, 0, 1));
    EXPECT_EQ(400U, restored.Target(100, 0, 1));

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestPidPlanRecallsResidentPagesAfterCapacityShrink)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    manager.remoteNumaInfo.privateInFlight = (uint64_t *)calloc(NM_COUNT(1), sizeof(uint64_t));
    ASSERT_NE(nullptr, manager.remoteNumaInfo.privateInFlight);
    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    ScopedPageSize pageSize(PAGESIZE_4K);

    ProcessAttr attr;
    InitRatioPairProcess(&attr, 100, 1, 500, 0, 50);
    attr.targetConfig.count = 2;
    attr.targetConfig.targets[1] = {2, 50, 0};
    attr.walkPage.nrPages[1] = 300;
    attr.walkPage.nrPage = 800;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 300;
    attr.managedLocalState.accountLocalMask[1] = BIT(0);
    PidSlotAdd(&manager, &attr);

    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 2) = 2;
    ASSERT_EQ(0, BuildPidPairPlans(&manager, &attr, nullptr, nullptr));
    EXPECT_EQ(44U, NM_AT(attr.strategyAttr.nrMigrateBackPages, 0, 1));
    EXPECT_EQ(0U, NM_AT(attr.strategyAttr.nrMigratePages, 0, 1));
    EXPECT_EQ(400U, NM_AT(attr.strategyAttr.nrMigratePages, 0, 2));

    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 0;
    ASSERT_EQ(0, BuildPidPairPlans(&manager, &attr, nullptr, nullptr));
    EXPECT_EQ(300U, NM_AT(attr.strategyAttr.nrMigrateBackPages, 0, 1));

    memset(&manager.slots, 0, sizeof(manager.slots));
    free(manager.remoteNumaInfo.privateInFlight);
    DestroyPairTargetManager(&manager);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestPidPlanSkipsOnlyForbiddenRemote)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    manager.remoteNumaInfo.privateInFlight = (uint64_t *)calloc(NM_COUNT(1), sizeof(uint64_t));
    ASSERT_NE(nullptr, manager.remoteNumaInfo.privateInFlight);
    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    ScopedPageSize pageSize(PAGESIZE_4K);

    ProcessAttr attr;
    InitRatioPairProcess(&attr, 100, 1, 800, 0, 50);
    attr.targetConfig.count = 2;
    attr.targetConfig.targets[1] = {2, 50, 0};
    attr.walkPage.nrPage = 800;
    PidSlotAdd(&manager, &attr);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 2;
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 2) = 2;

    /* 禁用的远端只冻结该 NUMA，其余远端（含迁回方向）照常规划 */
    EnvAtomicSet(&g_forbiddenNodes[2], NODE_FORBIDDEN_MIGBACK_DONE);
    ASSERT_EQ(0, BuildPidPairPlans(&manager, &attr, nullptr, nullptr));
    EXPECT_EQ(400U, NM_AT(attr.strategyAttr.nrMigratePages, 0, 1));
    EXPECT_EQ(0U, NM_AT(attr.strategyAttr.nrMigratePages, 0, 2));
    EXPECT_EQ(0U, NM_AT(attr.strategyAttr.nrMigrateBackPages, 0, 2));
    EnvAtomicSet(&g_forbiddenNodes[2], 0);

    memset(&manager.slots, 0, sizeof(manager.slots));
    free(manager.remoteNumaInfo.privateInFlight);
    DestroyPairTargetManager(&manager);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestPidPlansShareCapacityAndReserveInflightPages)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    manager.remoteNumaInfo.privateInFlight = (uint64_t *)calloc(NM_COUNT(1), sizeof(uint64_t));
    ASSERT_NE(nullptr, manager.remoteNumaInfo.privateInFlight);
    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    ScopedPageSize pageSize(PAGESIZE_4K);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;

    ProcessAttr first;
    ProcessAttr second;
    InitRatioPairProcess(&first, 100, 1, 800, 0, 50);
    InitRatioPairProcess(&second, 200, 1, 800, 0, 50);
    first.walkPage.nrPage = 800;
    second.walkPage.nrPage = 800;
    PidSlotAdd(&manager, &first);
    PidSlotAdd(&manager, &second);

    ASSERT_EQ(0, BuildPidPairPlans(&manager, &first, nullptr, nullptr));
    ASSERT_EQ(0, BuildPidPairPlans(&manager, &second, nullptr, nullptr));
    EXPECT_EQ(128U, NM_AT(first.strategyAttr.nrMigratePages, 0, 1));
    EXPECT_EQ(128U, NM_AT(second.strategyAttr.nrMigratePages, 0, 1));
    EXPECT_EQ(256U, NM_AT(manager.remoteNumaInfo.privateInFlight, 0, 1));

    /* 两个 PID 各有 200 页驻留时，缩容后的 256 页由二者共同承担。 */
    NM_AT(manager.remoteNumaInfo.privateInFlight, 0, 1) = 0;
    first.walkPage.nrPages[0] = second.walkPage.nrPages[0] = 600;
    first.walkPage.nrPages[1] = second.walkPage.nrPages[1] = 200;
    NM_AT(first.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 200;
    NM_AT(second.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 200;
    first.managedLocalState.accountLocalMask[1] = BIT(0);
    second.managedLocalState.accountLocalMask[1] = BIT(0);
    ASSERT_EQ(0, BuildPidPairPlans(&manager, &first, nullptr, nullptr));
    ASSERT_EQ(0, BuildPidPairPlans(&manager, &second, nullptr, nullptr));
    EXPECT_EQ(72U, NM_AT(first.strategyAttr.nrMigrateBackPages, 0, 1));
    EXPECT_EQ(72U, NM_AT(second.strategyAttr.nrMigrateBackPages, 0, 1));

    /* 共享容量同样要扣除另一个 PID 已预留的在途迁出。 */
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 0;
    manager.remoteNumaInfo.sharedSize[1] = 1;
    NM_AT(manager.remoteNumaInfo.privateInFlight, 0, 1) = 0;
    first.walkPage.nrPages[0] = second.walkPage.nrPages[0] = 800;
    first.walkPage.nrPages[1] = second.walkPage.nrPages[1] = 0;
    NM_AT(first.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 0;
    NM_AT(second.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 0;
    ASSERT_EQ(0, BuildPidPairPlans(&manager, &first, nullptr, nullptr));
    ASSERT_EQ(0, BuildPidPairPlans(&manager, &second, nullptr, nullptr));
    EXPECT_EQ(128U, NM_AT(first.strategyAttr.nrMigratePages, 0, 1));
    EXPECT_EQ(128U, NM_AT(second.strategyAttr.nrMigratePages, 0, 1));
    EXPECT_EQ(256U, NM_AT(manager.remoteNumaInfo.privateInFlight, 0, 1));

    memset(&manager.slots, 0, sizeof(manager.slots));
    free(manager.remoteNumaInfo.privateInFlight);
    DestroyPairTargetManager(&manager);
    FreeProcessAttrArrays(&first);
    FreeProcessAttrArrays(&second);
}

TEST_F(ManageTest, TestRemoteUsedIncludesSettledPagesBeforeNextScan)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    MOCKER(GetProcessManager).stubs().will(returnValue(&manager));
    ProcessAttr attr;
    InitRatioPairProcess(&attr, 100, 1, 800, 0, 50);
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 100;
    PidSlotAdd(&manager, &attr);

    CalRemoteMemUsed();
    EXPECT_EQ(100U, manager.remoteNumaInfo.usedInfo[1].used);
    EXPECT_EQ(100U, NM_AT(manager.remoteNumaInfo.privateUsedInfo, 0, 1).used);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestBuildAllPairPlanInputsKeepsTargetAndActualSnapshot)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;

    ProcessAttr attr;
    InitRatioPairProcess(&attr, 100, 1, 800, 0, 50);
    attr.walkPage.nrPage = 1100;
    attr.walkPage.nrPages[1] = 300;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 1) = 300;
    attr.managedLocalState.accountLocalMask[1] = BIT(0);
    memset(&manager.slots, 0, sizeof(manager.slots)); PidSlotAdd(&manager, &attr);

    PairPlan plans[OLD_LOCAL_NUMA_NUM * OLD_REMOTE_NUMA_NUM] = {};
    PairPidBudget pidBudgets[1] = {};
    size_t planCnt = 0;
    size_t pidBudgetCnt = 0;
    ASSERT_EQ(0, BuildAllPairPlanInputs(&manager, plans, OLD_LOCAL_NUMA_NUM * OLD_REMOTE_NUMA_NUM, &planCnt, pidBudgets, 1,
                                        &pidBudgetCnt));
    ASSERT_EQ(1U, planCnt);
    EXPECT_EQ(100, plans[0].pid);
    EXPECT_EQ(0, plans[0].localNid);
    EXPECT_EQ(1, plans[0].remoteNid);
    EXPECT_EQ(256U, plans[0].targetPages);
    EXPECT_EQ(300U, plans[0].actualPages);
    ASSERT_EQ(1U, pidBudgetCnt);
    EXPECT_EQ(100, pidBudgets[0].pid);
    EXPECT_EQ(1100U, pidBudgets[0].maxMigratePages);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

TEST_F(ManageTest, TestBuildAllPairTargetsFailureDoesNotPublishUsage)
{
    ProcessManager manager;
    InitPairTargetManager(&manager, 1);
    NM_AT(manager.remoteNumaInfo.privateSize, 0, 1) = 1;
    manager.remoteNumaInfo.usedInfo[1].used = 7;
    NM_AT(manager.remoteNumaInfo.privateUsedInfo, 0, 1).used = 5;

    ProcessAttr attr;
    InitRatioPairProcess(&attr, 100, 1, 800, 0, 50);
    memset(&manager.slots, 0, sizeof(manager.slots));
    PidSlotAdd(&manager, &attr);

    PairTarget target = {};
    size_t targetCnt = 1;
    int ret = BuildAllPairTargets(&manager, &target, 0, &targetCnt);
    EXPECT_EQ(-ENOSPC, ret);
    EXPECT_EQ(0U, targetCnt);
    EXPECT_EQ(7U, manager.remoteNumaInfo.usedInfo[1].used);
    EXPECT_EQ(5U, NM_AT(manager.remoteNumaInfo.privateUsedInfo, 0, 1).used);

    memset(&manager.slots, 0, sizeof(manager.slots));
    DestroyPairTargetManager(&manager);
}

extern "C" void SetRunMode(RunMode runMode);
TEST_F(ManageTest, TestSetRunMode)
{
    SetRunMode(WATERLINE_MODE);
    EXPECT_EQ(WATERLINE_MODE, g_runMode);
    SetRunMode(MEM_POOL_MODE);
    EXPECT_EQ(MEM_POOL_MODE, g_runMode);
}

extern "C" uint32_t GetNormalPageSize(void);
TEST_F(ManageTest, TestGetNormalPageSize)
{
    g_pageSizeNormal = PAGESIZE_4K;
    uint32_t ret = GetNormalPageSize();
    EXPECT_EQ(PAGESIZE_4K, ret);
}

extern "C" uint32_t GetHugePageSize(void);
TEST_F(ManageTest, TestGetHugePageSize)
{
    g_pageSizeHuge = PAGESIZE_2M;
    uint32_t ret = GetHugePageSize();
    EXPECT_EQ(PAGESIZE_2M, ret);
}

extern "C" uint32_t GetPageSize(void);
TEST_F(ManageTest, TestGetPageSize)
{
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    uint32_t ret = GetPageSize();
    EXPECT_EQ(PAGESIZE_4K, ret);
}

extern "C" int GetNrLocalNuma(void);
TEST_F(ManageTest, TestGetNrLocalNuma)
{
    g_processManager.nrLocalNuma = 4;
    int ret = GetNrLocalNuma();
    EXPECT_EQ(4, ret);
}

extern "C" bool IsHugeMode(void);
TEST_F(ManageTest, TestIsHugeModeTrue)
{
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    g_pageSizeHuge = PAGESIZE_2M;
    bool ret = IsHugeMode();
    EXPECT_EQ(true, ret);
}

TEST_F(ManageTest, TestIsHugeModeFalse)
{
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    g_pageSizeHuge = PAGESIZE_2M;
    bool ret = IsHugeMode();
    EXPECT_EQ(false, ret);
}

extern "C" bool IsMemoryLow(pid_t pid);
TEST_F(ManageTest, TestIsMemoryLowFalse)
{
    EnvMutexInit(&g_processManager.threadLock);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    bool ret = IsMemoryLow(9999);
    EXPECT_EQ(false, ret);
}

TEST_F(ManageTest, TestIsMemoryLowTrue)
{
    ProcessAttr attr = {};
    attr.pid = 1234;
    attr.isLowMem = true;
    attr.next = nullptr;
    EnvMutexInit(&g_processManager.threadLock);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    MOCKER(GetProcessAttr).stubs().will(returnValue(&attr));
    bool ret = IsMemoryLow(1234);
    EXPECT_EQ(true, ret);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

extern "C" int AddProcess(ProcessParam *param, PidType type);
TEST_F(ManageTest, TestAddProcessNormal)
{
    ProcessParam param = {};
    param.pid = 123;
    param.scanTime = 50;
    param.duration = 1;
    param.count = 1;
    param.numaParam[0].nid = 4;
    param.numaParam[0].ratio = 50;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nr[VM_TYPE] = 0;
    g_processManager.nrLocalNuma = 4;
    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(DetectPidType).stubs().will(returnValue(0));
    MOCKER(VMPreprocess).stubs().will(returnValue(0));
    MOCKER(GetPidNrPages).stubs().will(returnValue(0x100));
    MOCKER(EnvMutexLock).stubs().will(ignoreReturnValue());
    MOCKER(SyncAllProcessConfig).stubs().will(returnValue(0));
    MOCKER(EnvMutexUnlock).stubs().will(ignoreReturnValue());
    MOCKER(SetLocalNumaByCpu).stubs().will(invoke(AddAffinityLocalForTest));
    MOCKER(GetProcessNumaMapsObservation).stubs().will(invoke(AddEmptyCandidateResidentForTest));
    int ret = AddProcess(&param, VM_TYPE);
    EXPECT_EQ(0, ret);
    EXPECT_NE(nullptr, PmHeadAttr(&g_processManager));
    free(PmHeadAttr(&g_processManager));
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

TEST_F(ManageTest, TestSetLocalNumaByCpu)
{
    g_processManager.nrLocalNuma = 4;
    EnvMutexInit(&g_processManager.threadLock);
    CPU_ZERO(&g_fake_cpu_mask);
    CPU_SET(1, &g_fake_cpu_mask);
    uint32_t nodeBitmap = 0;
    MOCKER(sched_getaffinity).stubs().will(invoke(fake_sched_getaffinity));
    MOCKER(GetNodeFromCpu).stubs().will(returnValue(0));
    int ret = SetLocalNumaByCpu(1, &nodeBitmap);
    EXPECT_EQ(0, ret);
}

extern "C" bool IsRemoteNidValid(int nid);
TEST_F(ManageTest, TestIsRemoteNidValid)
{
    g_processManager.nrLocalNuma = 4;
    bool ret = IsRemoteNidValid(4);
    EXPECT_EQ(true, ret);
    ret = IsRemoteNidValid(0);
    EXPECT_EQ(false, ret);
}

extern "C" int InitGroupedUsedPages(pid_t pid, GroupMigrationPolicy *policy, const uint64_t numaPages[SMAP_MAX_NUMNODES]);
TEST_F(ManageTest, TestInitGroupedUsedPages)
{
    pid_t pid = 1234;
    GroupMigrationPolicy policy = {};
    uint64_t numaPages[SMAP_MAX_NUMNODES] = {0};
    policy.enabled = true;
    policy.groupCount = 1;
    policy.groups[0].targetCount = 1;
    policy.groups[0].targets[0].nid = 4;
    policy.groups[0].targets[0].quotaPages = 10; // quotaPages must be set
    numaPages[4] = 5;                            // residentPages <= quotaPages
    g_processManager.nrLocalNuma = 4;
    /* InitGroupedUsedPages 按 for_each_remote_nid 遍历，需注册远端节点 4 */
    g_remoteNids[0] = 4;
    g_nrRemote = 1;
    int ret = InitGroupedUsedPages(pid, &policy, numaPages);
    g_nrRemote = 0;
    EXPECT_EQ(0, ret);
    EXPECT_EQ((uint64_t)5, policy.groups[0].targets[0].usedPages);
}

// === Additional manage.c tests for uncovered getter/setter and auto_remove ===

extern "C" RunMode GetRunMode(void);
TEST_F(ManageTest, TestGetRunMode)
{
    g_runMode = WATERLINE_MODE;
    RunMode ret = GetRunMode();
    EXPECT_EQ(WATERLINE_MODE, ret);
}

extern "C" bool IsHugeMode(void);
TEST_F(ManageTest, TestGetCurrentMaxNrPid4K)
{
    g_processManager.tracking.pageSize = PAGESIZE_4K;
    int ret = GetCurrentMaxNrPid();
    EXPECT_EQ(MAX_4K_PROCESSES_CNT, ret);
}

TEST_F(ManageTest, TestGetCurrentMaxNrPid2M)
{
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    int ret = GetCurrentMaxNrPid();
    EXPECT_EQ(MAX_2M_PROCESSES_CNT, ret);
    g_processManager.tracking.pageSize = PAGESIZE_4K;
}

extern "C" ProcessAttr *GetProcessAttr(pid_t pid);
TEST_F(ManageTest, TestGetProcessAttrFound)
{
    ProcessAttr p1 = {.pid = 1, .next = nullptr};
    ProcessAttr p2 = {.pid = 2, .next = nullptr};
    p1.next = &p2;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &p1);
    PidSlotAdd(&g_processManager, &p2);
    ProcessAttr *ret = GetProcessAttr(1);
    EXPECT_EQ(1, ret->pid);

    ret = GetProcessAttr(2);
    EXPECT_EQ(2, ret->pid);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

TEST_F(ManageTest, TestGetProcessAttrNotFound)
{
    ProcessAttr p1 = {.pid = 1, .next = nullptr};
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &p1);
    ProcessAttr *ret = GetProcessAttr(3);
    EXPECT_EQ(nullptr, ret);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
}

TEST_F(ManageTest, TestGetProcessAttrNullList)
{
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    ProcessAttr *ret = GetProcessAttr(1);
    EXPECT_EQ(nullptr, ret);
}

TEST_F(ManageTest, TestIsMemoryLowPathFailed2)
{
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(-1));
    bool ret = IsMemoryLow(123);
    EXPECT_EQ(false, ret);
}

TEST_F(ManageTest, TestIsMemoryLowFileOpenFailed2)
{
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(fopen).stubs().will(returnValue(static_cast<FILE *>(nullptr)));
    bool ret = IsMemoryLow(123);
    EXPECT_EQ(false, ret);
}

TEST_F(ManageTest, TestIsMemoryLowNormal2)
{
    static FILE fake_file;
    char buf[] = "100";
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(fopen).stubs().will(returnValue(&fake_file));
    MOCKER(fgets).stubs().will(returnValue(&buf[0])).then(returnValue(static_cast<char *>(nullptr)));
    MOCKER(fclose).stubs().will(returnValue(0));
    MOCKER((int (*)(char const *, char const *, void *))sscanf_s).stubs().will(returnValue(1));
    bool ret = IsMemoryLow(123);
    EXPECT_EQ(false, ret);
}

TEST_F(ManageTest, TestSetLocalNumaByCpuAffinityFailed)
{
    MOCKER(sched_getaffinity).stubs().will(returnValue(-1));
    uint32_t nodeBitmap = 0;
    int ret = SetLocalNumaByCpu(1, &nodeBitmap);
    EXPECT_EQ(-EINVAL, ret);
}

extern "C" void FreeProceccesAttr(ProcessAttr *attr);
TEST_F(ManageTest, TestFreeProceccesAttrNull)
{
    FreeProceccesAttr(nullptr);
    // Should not crash
}

extern "C" void SetAdaptMem(bool enable);
extern "C" bool g_adaptLocalMem;
TEST_F(ManageTest, TestSetAdaptMemEnable)
{
    SetAdaptMem(true);
    EXPECT_EQ(true, g_adaptLocalMem);
}

TEST_F(ManageTest, TestSetAdaptMemDisable)
{
    SetAdaptMem(false);
    EXPECT_EQ(false, g_adaptLocalMem);
}

TEST_F(ManageTest, TestDetectPidTypeValid)
{
    MOCKER(PidIsValid).stubs().will(returnValue(true));
    MOCKER(GetPidTypeFromComm).stubs().will(returnValue((int)VM_TYPE));
    int ret = DetectPidType(1);
    EXPECT_EQ(VM_TYPE, ret);
}

extern "C" bool IsMultiNumaVm(ProcessAttr *process);
TEST_F(ManageTest, TestIsMultiNumaVmSingleRemote)
{
    ProcessAttr attr = {};
    attr.type = VM_TYPE;
    attr.remoteNumaCnt = 1;
    attr.numaAttr.numaNodes = BmFromWord(0b00000001);
    g_processManager.nrLocalNuma = 4;
    bool ret = IsMultiNumaVm(&attr);
    EXPECT_EQ(false, ret);
}

TEST_F(ManageTest, TestIsMultiNumaVmMultiRemote)
{
    ProcessAttr attr = {};
    attr.type = VM_TYPE;
    attr.remoteNumaCnt = 2;
    bool ret = IsMultiNumaVm(&attr);
    EXPECT_EQ(true, ret);
}

TEST_F(ManageTest, TestIsMultiNumaVmProcessType)
{
    ProcessAttr attr = {};
    attr.type = PROCESS_TYPE;
    attr.remoteNumaCnt = 2;
    bool ret = IsMultiNumaVm(&attr);
    EXPECT_EQ(false, ret);
}

extern "C" int DestroyProcessManager();
TEST_F(ManageTest, TestDestroyProcessManagerWithProcesses)
{
    ProcessAttr attr = {};
    attr.pid = 1;
    attr.next = nullptr;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    EnvMutexInit(&g_processManager.threadLock);
    EnvMutexInit(&g_processManager.threadLock);
    MOCKER(AccessIoctlRemoveAllPid).stubs().will(returnValue(0));
    MOCKER(FreeProceccesAttr).stubs().will(ignoreReturnValue());
    int ret = DestroyProcessManager();
    EXPECT_EQ(0, ret);
}

extern "C" int GetNrLocalNuma(void);
extern "C" uint32_t GetNormalPageSize(void);
extern "C" uint32_t GetHugePageSize(void);
extern "C" uint32_t GetPageSize(void);
extern "C" int AddProcess(ProcessParam *param, PidType type);
TEST_F(ManageTest, TestAddProcessLimitReached)
{
    uint32_t savedNr = g_processManager.nr[VM_TYPE];
    g_processManager.nr[VM_TYPE] = MAX_2M_PROCESSES_CNT;
    g_pageSizeHuge = PAGESIZE_2M;
    g_processManager.tracking.pageSize = PAGESIZE_2M;
    ProcessParam param = {};
    param.pid = 123;
    param.count = 1;
    int ret = AddProcess(&param, VM_TYPE);
    EXPECT_EQ(-EINVAL, ret);
    g_processManager.nr[VM_TYPE] = savedNr;
    g_processManager.tracking.pageSize = PAGESIZE_4K;
}

/* ====== Coverage-boosting tests for manage.c ====== */

extern "C" bool IsZeroRemoteTargetConfig(ProcessParam *param);
TEST_F(ManageTest, TestIsZeroRemoteTargetConfigNull)
{
    bool ret = IsZeroRemoteTargetConfig(nullptr);
    EXPECT_EQ(false, ret);
}

TEST_F(ManageTest, TestIsZeroRemoteTargetConfigZeroCount)
{
    ProcessParam param = {.count = 0};
    bool ret = IsZeroRemoteTargetConfig(&param);
    EXPECT_EQ(true, ret);
}

extern "C" uint8_t g_criticalErrNodes[SMAP_NODE_CAP_LIMIT];
extern "C" void UpdateRemoteNumaCriticalErr(void);
extern "C" bool IsRemoteNumaCriticalErr(int nid);

TEST_F(ManageTest, TestIsRemoteNumaCriticalErrNidBelowLocal)
{
    g_processManager.nrLocalNuma = 4;
    bool ret = IsRemoteNumaCriticalErr(2);
    EXPECT_FALSE(ret);
}

TEST_F(ManageTest, TestIsRemoteNumaCriticalErrNidOutOfRange)
{
    g_processManager.nrLocalNuma = 4;
    bool ret = IsRemoteNumaCriticalErr(SMAP_MAX_NUMNODES);
    EXPECT_FALSE(ret);
}

TEST_F(ManageTest, TestIsRemoteNumaCriticalErrNotCritical)
{
    g_processManager.nrLocalNuma = 4;
    g_criticalErrNodes[4] = 0;
    bool ret = IsRemoteNumaCriticalErr(4);
    EXPECT_FALSE(ret);
}

TEST_F(ManageTest, TestIsRemoteNumaCriticalErrIsCritical)
{
    g_processManager.nrLocalNuma = 4;
    g_criticalErrNodes[4] = 1;
    bool ret = IsRemoteNumaCriticalErr(4);
    EXPECT_TRUE(ret);
    g_criticalErrNodes[4] = 0;
}

TEST_F(ManageTest, TestUpdateRemoteNumaCriticalErr)
{
    g_processManager.nrLocalNuma = 4;
    memset(g_criticalErrNodes, 0, sizeof(g_criticalErrNodes));
    UpdateRemoteNumaCriticalErr();
    UpdateRemoteNumaCriticalErr();
    UpdateRemoteNumaCriticalErr();
}

TEST_F(ManageTest, TestProcessManagerInitCriticalErrNodesFailed)
{
    uint32_t pageType = PAGETYPE_NORMAL;
    int ret;
    MOCKER(memset_s).stubs().will(returnValue(EOK)).then(returnValue(1));
    ret = ProcessManagerInit(pageType);
    EXPECT_EQ(-1, ret);
    GlobalMockObject::verify();
}

/* ========== ValidateProcessTargetConfig tests ========== */

TEST_F(ManageTest, TestValidateProcessTargetConfigNull)
{
    EXPECT_EQ(-EINVAL, ValidateProcessTargetConfig(nullptr));
}

TEST_F(ManageTest, TestValidateProcessTargetConfigRatioModeValid)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_RATIO_MODE;
    config.sourceLocalNid = NUMA_NO_NODE;
    config.count = 2;
    config.targets[0].remoteNid = 4;
    config.targets[0].ratio = 50;
    config.targets[1].remoteNid = 5;
    config.targets[1].ratio = 40;
    EXPECT_EQ(0, ValidateProcessTargetConfig(&config));
}

TEST_F(ManageTest, TestValidateProcessTargetConfigRatioModeDuplicateNid)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_RATIO_MODE;
    config.sourceLocalNid = NUMA_NO_NODE;
    config.count = 2;
    config.targets[0].remoteNid = 4;
    config.targets[0].ratio = 50;
    config.targets[1].remoteNid = 4;
    config.targets[1].ratio = 30;
    EXPECT_EQ(-EINVAL, ValidateProcessTargetConfig(&config));
}

TEST_F(ManageTest, TestValidateProcessTargetConfigRatioModeExceedHundred)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_RATIO_MODE;
    config.sourceLocalNid = NUMA_NO_NODE;
    config.count = 2;
    config.targets[0].remoteNid = 4;
    config.targets[0].ratio = 60;
    config.targets[1].remoteNid = 5;
    config.targets[1].ratio = 50;
    EXPECT_EQ(-EINVAL, ValidateProcessTargetConfig(&config));
}

TEST_F(ManageTest, TestValidateProcessTargetConfigRatioModeSingleExceedHundred)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_RATIO_MODE;
    config.sourceLocalNid = NUMA_NO_NODE;
    config.count = 1;
    config.targets[0].remoteNid = 4;
    config.targets[0].ratio = 101;
    EXPECT_EQ(-EINVAL, ValidateProcessTargetConfig(&config));
}

TEST_F(ManageTest, TestValidateProcessTargetConfigMemSizeModeValid)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_MEMSIZE_MODE;
    config.sourceLocalNid = NUMA_NO_NODE;
    config.count = 1;
    config.targets[0].remoteNid = 4;
    config.targets[0].memSizeKB = 4096;
    EXPECT_EQ(0, ValidateProcessTargetConfig(&config));
}

TEST_F(ManageTest, TestValidateProcessTargetConfigMemSizeModeNotAligned)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_MEMSIZE_MODE;
    config.sourceLocalNid = NUMA_NO_NODE;
    config.count = 1;
    config.targets[0].remoteNid = 4;
    /* pageSizeKB = 4 (normal mode), 3 is not page-aligned */
    config.targets[0].memSizeKB = 3;
    EXPECT_EQ(-EINVAL, ValidateProcessTargetConfig(&config));
}

TEST_F(ManageTest, TestValidateProcessTargetConfigSourceLocalNid)
{
    ProcessTargetConfig config = {};
    config.migrateMode = MIG_RATIO_MODE;
    config.sourceLocalNid = 3;
    g_processManager.nrLocalNuma = 4;

    EXPECT_EQ(0, ValidateProcessTargetConfig(&config));
    config.sourceLocalNid = 4;
    EXPECT_EQ(-EINVAL, ValidateProcessTargetConfig(&config));
    config.sourceLocalNid = NUMA_NO_NODE - 1;
    EXPECT_EQ(-EINVAL, ValidateProcessTargetConfig(&config));
}

/* ========== BuildProcessTargetConfigFromParam tests ========== */

TEST_F(ManageTest, TestBuildProcessTargetConfigFromParamNull)
{
    ProcessTargetConfig config = {};
    EXPECT_EQ(-EINVAL, BuildProcessTargetConfigFromParam(nullptr, &config));
    EXPECT_EQ(-EINVAL, BuildProcessTargetConfigFromParam((ProcessParam *)1, nullptr));
}

TEST_F(ManageTest, TestBuildProcessTargetConfigFromParamCountInvalid)
{
    ProcessParam param = {};
    ProcessTargetConfig config = {};
    param.count = -1;
    EXPECT_EQ(-EINVAL, BuildProcessTargetConfigFromParam(&param, &config));
    param.count = SMAP_MAX_NUMNODES + 1;
    EXPECT_EQ(-EINVAL, BuildProcessTargetConfigFromParam(&param, &config));
}

TEST_F(ManageTest, TestBuildProcessTargetConfigFromParamZeroCount)
{
    ProcessParam param = {};
    ProcessTargetConfig config = {};
    param.count = 0;
    EXPECT_EQ(0, BuildProcessTargetConfigFromParam(&param, &config));
    EXPECT_EQ(0U, config.count);
    EXPECT_EQ(MIG_RATIO_MODE, config.migrateMode);
    EXPECT_EQ(NUMA_NO_NODE, config.sourceLocalNid);
}

TEST_F(ManageTest, TestBuildProcessTargetConfigFromParamDefaultL2Node)
{
    ProcessParam param = {};
    ProcessTargetConfig config = {};
    param.count = 1;
    param.numaParam[0].nid = DEFAULT_L2_NODE;
    EXPECT_EQ(0, BuildProcessTargetConfigFromParam(&param, &config));
    EXPECT_EQ(0U, config.count);
    EXPECT_EQ(NUMA_NO_NODE, config.sourceLocalNid);
}

TEST_F(ManageTest, TestBuildProcessTargetConfigFromParamRatioMode)
{
    ProcessParam param = {};
    ProcessTargetConfig config = {};
    param.count = 2;
    param.numaParam[0].nid = 4;
    param.numaParam[0].ratio = 50;
    param.numaParam[0].migrateMode = MIG_RATIO_MODE;
    param.numaParam[1].nid = 5;
    param.numaParam[1].ratio = 30;
    param.numaParam[1].migrateMode = MIG_RATIO_MODE;
    EXPECT_EQ(0, BuildProcessTargetConfigFromParam(&param, &config));
    EXPECT_EQ(MIG_RATIO_MODE, config.migrateMode);
    EXPECT_EQ(NUMA_NO_NODE, config.sourceLocalNid);
    EXPECT_EQ(2U, config.count);
    EXPECT_EQ(4, config.targets[0].remoteNid);
    EXPECT_EQ(50, config.targets[0].ratio);
    EXPECT_EQ(5, config.targets[1].remoteNid);
    EXPECT_EQ(30, config.targets[1].ratio);
}

TEST_F(ManageTest, TestBuildProcessTargetConfigFromParamMixedModes)
{
    ProcessParam param = {};
    ProcessTargetConfig config = {};
    param.count = 2;
    param.numaParam[0].nid = 4;
    param.numaParam[0].migrateMode = MIG_RATIO_MODE;
    param.numaParam[1].nid = 5;
    param.numaParam[1].migrateMode = MIG_MEMSIZE_MODE;
    EXPECT_EQ(-EINVAL, BuildProcessTargetConfigFromParam(&param, &config));
}

TEST_F(ManageTest, TestBuildProcessTargetConfigFromParamDuplicateNid)
{
    ProcessParam param = {};
    ProcessTargetConfig config = {};
    param.count = 2;
    param.numaParam[0].nid = 4;
    param.numaParam[0].migrateMode = MIG_RATIO_MODE;
    param.numaParam[1].nid = 4;
    param.numaParam[1].migrateMode = MIG_RATIO_MODE;
    EXPECT_EQ(-EINVAL, BuildProcessTargetConfigFromParam(&param, &config));
}

TEST_F(ManageTest, TestBuildProcessTargetConfigFromParamTargetConfigValid)
{
    ProcessParam param = {};
    ProcessTargetConfig config = {};
    param.targetConfigValid = true;
    param.targetConfig.migrateMode = MIG_RATIO_MODE;
    param.targetConfig.sourceLocalNid = 2;
    param.targetConfig.count = 1;
    param.targetConfig.targets[0].remoteNid = 4;
    param.targetConfig.targets[0].ratio = 50;
    g_processManager.nrLocalNuma = 4;
    EXPECT_EQ(0, BuildProcessTargetConfigFromParam(&param, &config));
    EXPECT_EQ(MIG_RATIO_MODE, config.migrateMode);
    EXPECT_EQ(2, config.sourceLocalNid);
    EXPECT_EQ(1U, config.count);
    EXPECT_EQ(4, config.targets[0].remoteNid);
}

/* ========== SetGroupedProcessConfig tests ========== */

TEST_F(ManageTest, TestSetGroupedProcessConfigBasic)
{
    ProcessAttr attr = {};
    GroupMigrationPolicy policy = {};
    policy.enabled = true;
    policy.groupCount = 1;
    policy.groups[0].targetCount = 1;
    policy.groups[0].targets[0].nid = 4;
    policy.groups[0].targets[0].quotaPages = 1024;

    NumaBitmap bm = BmFromWord(BIT(0) | BIT(4));
    SetGroupedProcessConfig(&attr, 1234, &bm, &policy);
    NumaBitmapFree(&bm);

    EXPECT_EQ(1234, attr.pid);
    EXPECT_EQ(NORMAL_SCAN, attr.scanType);
    EXPECT_EQ(VM_TYPE, attr.type);
    EXPECT_EQ(MIG_MEMSIZE_MODE, attr.migrateMode);
    EXPECT_EQ(true, attr.enableSwap);
    EXPECT_EQ(HUNDRED, attr.initLocalMemRatio);
    EXPECT_EQ(BIT(0) | BIT(4), attr.numaAttr.numaNodes.bits[0]);
    EXPECT_EQ(true, attr.groupPolicy.enabled);
    EXPECT_EQ(1, attr.groupPolicy.groupCount);
    EXPECT_EQ(false, attr.autoRemoveWhenRemoteEmpty);
    EXPECT_EQ(false, attr.syncWaitRemoteEmpty);
    EXPECT_EQ(false, attr.syncWaitRemoteEmptySnapshotValid);
}

TEST_F(ManageTest, TestSetGroupedProcessConfigOverwritesAttr)
{
    ProcessAttr attr = {};
    attr.pid = 100;
    attr.scanType = HAM_SCAN;
    attr.type = PROCESS_TYPE;
    GroupMigrationPolicy policy = {};
    policy.groupCount = 2;

    g_processManager.nrLocalNuma = 4;
    NumaBitmap bm = BmFromWord(BIT(0) | BIT(1) | BIT(4));
    SetGroupedProcessConfig(&attr, 5678, &bm, &policy);
    NumaBitmapFree(&bm);

    EXPECT_EQ(5678, attr.pid);
    EXPECT_EQ(NORMAL_SCAN, attr.scanType);
    EXPECT_EQ(VM_TYPE, attr.type);
    EXPECT_EQ(2, attr.groupPolicy.groupCount);
    NumaBitmap groupedBm = BmFromWord(BIT(0) | BIT(1) | BIT(4));
    EXPECT_EQ(NumaGetL2Count(&groupedBm, 4), attr.remoteNumaCnt);
}

/* ========== IsAllL2NodePidInState tests ========== */

TEST_F(ManageTest, TestIsAllL2NodePidInStateEmptyList)
{
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nrLocalNuma = 4;
    MOCKER(EnvMutexLock).stubs().will(ignoreReturnValue());
    MOCKER(EnvMutexUnlock).stubs().will(ignoreReturnValue());
    EXPECT_TRUE(IsAllL2NodePidInState(PROC_MOVE, 4));
}

TEST_F(ManageTest, TestIsAllL2NodePidInStateNoL2Pid)
{
    /* All processes belong to a different L2 node, so none are checked */
    ProcessAttr attr1 = {};
    attr1.pid = 100;
    attr1.state = PROC_MIGRATE;
    attr1.numaAttr.numaNodes = BmFromWord(BIT(5) | BIT(6));
    attr1.next = nullptr;
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr1);
    g_processManager.nrLocalNuma = 4;

    MOCKER(EnvMutexLock).stubs().will(ignoreReturnValue());
    MOCKER(EnvMutexUnlock).stubs().will(ignoreReturnValue());
    /* No L2-4 process found → vacuously true */
    EXPECT_TRUE(IsAllL2NodePidInState(PROC_MOVE, 4));
}

/* ========== manage_scan.c tests ========== */

extern "C" int ReadPidActcData(ProcessAttr *attr, struct ProcessMemBitmap *pmb);
extern "C" int FillPidData(ProcessAttr *attr, struct ProcessMemBitmap *pmb);
extern "C" int RefreshAllPidData(void);

TEST_F(ManageTest, TestReadPidActcDataOpenFail)
{
    ProcessAttr attr = {.pid = 123};
    struct ProcessMemBitmap pmb = {};
    MOCKER(open).stubs().will(returnValue(-1));
    int ret = ReadPidActcData(&attr, &pmb);
    EXPECT_EQ(-ENODEV, ret);
}

TEST_F(ManageTest, TestReadPidActcDataNoPages)
{
    ProcessAttr attr = {.pid = 123};
    struct ProcessMemBitmap pmb = {};
    int fd = 10;
    MOCKER(open).stubs().will(returnValue(fd));
    MOCKER(close).stubs().will(returnValue(0));
    MOCKER(DistributeActcData).expects(once());
    int ret = ReadPidActcData(&attr, &pmb);
    EXPECT_EQ(0, ret);
}

TEST_F(ManageTest, TestFillPidDataReadFail)
{
    ProcessAttr attr = {.pid = 123};
    struct ProcessMemBitmap pmb = {};
    MOCKER(ReadPidActcData).stubs().will(returnValue(-EIO));
    int ret = FillPidData(&attr, &pmb);
    EXPECT_EQ(-EIO, ret);
}

TEST_F(ManageTest, TestFillPidDataSuccess)
{
    ProcessAttr attr = {.pid = 123};
    struct ProcessMemBitmap pmb = {};
    MOCKER(ReadPidActcData).stubs().will(returnValue(0));
    MOCKER(CalcActcStats).stubs().will(ignoreReturnValue());
    int ret = FillPidData(&attr, &pmb);
    EXPECT_EQ(0, ret);
}

static int StubWalkPagemapFillPages(int fd, unsigned long cmd, void *arg)
{
    (void)fd;
    struct ProcessMemBitmap *pmb = (struct ProcessMemBitmap *)arg;
    EXPECT_EQ((unsigned long)SMAP_ACCESS_WALK_PAGEMAP, cmd);
    if (pmb == nullptr) {
        return -1;
    }
    pmb->nrPages[0] = 5;
    return 0;
}

static int StubWalkPagemapEsrch(int fd, unsigned long cmd, void *arg)
{
    (void)fd;
    (void)arg;
    EXPECT_EQ((unsigned long)SMAP_ACCESS_WALK_PAGEMAP, cmd);
    errno = ESRCH;
    return -1;
}

TEST_F(ManageTest, TestAccessIoctlWalkPagemapPerPid)
{
    struct ProcessMemBitmap pmb = {.pid = 100};

    /* 成功：ioctl回填nrPages */
    MOCKER(reinterpret_cast<int (*)(int, unsigned long, void *)>(ioctl)).stubs().will(invoke(StubWalkPagemapFillPages));
    EXPECT_EQ(0, AccessIoctlWalkPagemap(100, &pmb));
    EXPECT_EQ(100, pmb.pid);
    EXPECT_EQ(5U, pmb.nrPages[0]);

    /* 未跟踪pid：内核返回ESRCH，映射为-ESRCH */
    GlobalMockObject::verify();
    MOCKER(reinterpret_cast<int (*)(int, unsigned long, void *)>(ioctl)).stubs().will(invoke(StubWalkPagemapEsrch));
    EXPECT_EQ(-ESRCH, AccessIoctlWalkPagemap(200, &pmb));

    /* 参数为空 */
    EXPECT_EQ(-EINVAL, AccessIoctlWalkPagemap(100, nullptr));
}

TEST_F(ManageTest, TestRefreshAllPidDataWalkFail)
{
    ProcessAttr attr = {.pid = 100};
    attr.scanType = NORMAL_SCAN;

    EnvMutexInit(&g_processManager.threadLock);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    PidSlotAdd(&g_processManager, &attr);
    g_processManager.nrLocalNuma = 4;

    MOCKER(AccessIoctlWalkPagemap).stubs().will(returnValue(-EBADF));
    MOCKER(CalcMigrateNrPagesPerPidMultiNuma).stubs().will(ignoreReturnValue());
    /* 单pid查询失败仅计数，RefreshAllPidData返回失败pid数 */
    int ret = RefreshAllPidData();
    EXPECT_EQ(1, ret);
}

TEST_F(ManageTest, TestRefreshManagedLocalStatePeriodicKeepsNumaNodes)
{
    ProcessAttr attr = {.pid = 100};
    attr.numaAttr.numaNodes = BmFromWord(0x0F);
    attr.scanType = NORMAL_SCAN;
    attr.scanTime = 100;
    attr.duration = 200;
    MOCKER(RefreshManagedLocalState).stubs().will(returnValue(0));
    /* numaNodes is synthesized in user-state; periodic refresh must not touch it. */
    MOCKER(AccessIoctlAddPid).expects(never());
    int ret = RefreshManagedLocalStatePeriodic(&attr);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(0x0FUL, attr.numaAttr.numaNodes.bits[0]);
}

TEST_F(ManageTest, TestRefreshAllPidDataSuccessNoProcess)
{
    EnvMutexInit(&g_processManager.threadLock);
    memset(&g_processManager.slots, 0, sizeof(g_processManager.slots));
    g_processManager.nrLocalNuma = 4;

    MOCKER(CalcMigrateNrPagesPerPidMultiNuma).stubs().will(ignoreReturnValue());
    EXPECT_EQ(0, RefreshAllPidData());
}

static int StubAccessWalkFillPages(pid_t pid, struct ProcessMemBitmap *pmb)
{
    (void)pid;
    memset(pmb, 0, sizeof(*pmb));
    pmb->nrPages[0] = 5;
    return 0;
}

static int StubAccessWalkFillResidualRemote(pid_t pid, struct ProcessMemBitmap *pmb)
{
    (void)pid;
    memset(pmb, 0, sizeof(*pmb));
    pmb->nrPages[0] = 4;
    /* 旧迁移目标远端已被新目标替换，但仍驻留页面 */
    pmb->nrPages[3] = 6;
    return 0;
}

static int StubAccessWalkEsrch(pid_t pid, struct ProcessMemBitmap *pmb)
{
    (void)pid;
    (void)pmb;
    return -ESRCH;
}

TEST_F(ManageTest, TestBuildPidDataSuccess)
{
    ProcessAttr attr = {.pid = 100};
    attr.scanType = NORMAL_SCAN;

    /* BuildPidData 尾部会走 CalibratePairAccount，需要 strategyAttr 二维数组已分配 */
    g_processManager.nrLocalNuma = 4;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));

    /* nrPages[0]=5：走真实read路径，统计被mock；验证walk结果写入walkPage */
    MOCKER(AccessIoctlWalkPagemap).stubs().will(invoke(StubAccessWalkFillPages));
    MOCKER(open).stubs().will(returnValue(1));
    MOCKER(read).stubs().will(returnValue(static_cast<ssize_t>(5 * sizeof(ActcData))));
    MOCKER(close).stubs().will(returnValue(0));
    MOCKER(CalcActcStats).stubs().will(ignoreReturnValue());
    MOCKER(RefreshManagedLocalStatePeriodic).stubs().will(returnValue(0));
    int ret = BuildPidData(&attr);
    EXPECT_EQ(0, ret);
    EXPECT_EQ(5U, attr.walkPage.nrPages[0]);
    EXPECT_EQ(5U, attr.walkPage.nrPage);
    EXPECT_EQ(5U, attr.scanAttr.actcLen[0]);
    FreeProcessAttrArrays(&attr);
}

TEST_F(ManageTest, TestBuildPidDataKeepsResidualRemoteInL2)
{
    ProcessAttr attr = {.pid = 101};
    attr.scanType = NORMAL_SCAN;
    g_processManager.nrLocalNuma = 2;
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    /* CalibratePairAccount 重建远端 Pair 账本时会读 remoteNumaInfo.privateSize，须先分配 */
    ASSERT_EQ(0, InitRemoteNumaInfoArrays());

    /* targetConfig 为空：远端位只能来自本轮驻留页，须保留到迁回完成 */
    MOCKER(AccessIoctlWalkPagemap).stubs().will(invoke(StubAccessWalkFillResidualRemote));
    MOCKER(open).stubs().will(returnValue(1));
    MOCKER(read).stubs().will(returnValue(static_cast<ssize_t>(10 * sizeof(ActcData))));
    MOCKER(close).stubs().will(returnValue(0));
    MOCKER(CalcActcStats).stubs().will(ignoreReturnValue());
    MOCKER(RefreshManagedLocalStatePeriodic).stubs().will(returnValue(0));

    ASSERT_EQ(0, BuildPidData(&attr));
    EXPECT_TRUE(NumaBitmapTest(&attr.numaAttr.numaNodes, 3));
    FreeProcessAttrArrays(&attr);
    free(g_processManager.remoteNumaInfo.privateSize);
    free(g_processManager.remoteNumaInfo.privateUsedInfo);
    free(g_processManager.remoteNumaInfo.privateInFlight);
    g_processManager.remoteNumaInfo.privateSize = nullptr;
    g_processManager.remoteNumaInfo.privateUsedInfo = nullptr;
    g_processManager.remoteNumaInfo.privateInFlight = nullptr;
}

TEST_F(ManageTest, TestBuildPidDataUntrackedPid)
{
    ProcessAttr attr = {.pid = 200};
    attr.scanType = NORMAL_SCAN;

    /* 内核未跟踪该pid：静默跳过，不读频次 */
    MOCKER(AccessIoctlWalkPagemap).stubs().will(invoke(StubAccessWalkEsrch));
    EXPECT_EQ(0, BuildPidData(&attr));
}

TEST_F(ManageTest, TestBuildPidDataNullAttr)
{
    EXPECT_EQ(-EINVAL, BuildPidData(nullptr));
}

/* ========== manage_pair.c white-list deduction tests ========== */

extern "C" uint64_t BuildManagedTotalPages(const ProcessAttr *attr, int nrLocalNuma);

TEST_F(ManageTest, TestBuildManagedTotalPagesDeductWhiteNum)
{
    ProcessAttr attr = {};
    attr.managedLocalState.managedLocalMask = 0x3;
    attr.walkPage.nrPages[0] = 100;
    attr.walkPage.nrPages[1] = 50;
    attr.walkPage.nrPages[2] = 7;            // 远端页数不扣白名单

    /* actCount 为堆分配数组，须先初始化再写 whiteNum */
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    attr.scanAttr.actCount[0].whiteNum = 30;
    attr.scanAttr.actCount[1].whiteNum = 60; // 白名单页数超过页数时饱和扣到 0

    /* (100 - 30) + (50 - 60 => 0) + 7 */
    EXPECT_EQ((uint64_t)77, BuildManagedTotalPages(&attr, 2));
    FreeProcessAttrArrays(&attr);
}

extern "C" void BuildLocalRemainingPages(const ProcessAttr *attr, const PairRequestContext *context,
                                         uint64_t *pairRequests, uint64_t remainingPages[SMAP_MAX_NUMNODES]);

TEST_F(ManageTest, TestBuildLocalRemainingPagesDeductWhiteNum)
{
    ProcessAttr attr = {};
    PairRequestContext context = {};
    uint64_t *pairRequests = (uint64_t *)calloc(NM_COUNT(SMAP_MAX_NUMNODES), sizeof(uint64_t));
    uint64_t remainingPages[SMAP_MAX_NUMNODES] = {0};

    ASSERT_NE(nullptr, pairRequests);
    context.nrLocalNuma = 2;
    attr.walkPage.nrPages[0] = 100;
    attr.walkPage.nrPages[1] = 10;
    MOCKER(GetNrLocalNuma).stubs().will(returnValue(4));
    ASSERT_EQ(0, InitProcessAttrArrays(&attr));
    /* actCount 为堆分配数组，须在 InitProcessAttrArrays 之后写 whiteNum */
    attr.scanAttr.actCount[0].whiteNum = 30;
    attr.scanAttr.actCount[1].whiteNum = 40; // 饱和扣到 0
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 0, 2) = 20;
    NM_AT(attr.strategyAttr.remoteNrPagesAfterMigrate, 1, 2) = 5;
    NM_AT(pairRequests, 0, 2) = 10;
    NM_AT(pairRequests, 1, 2) = 5;

    BuildLocalRemainingPages(&attr, &context, pairRequests, remainingPages);

    /* local0: (100 - 30) + 20 - 10 */
    EXPECT_EQ((uint64_t)80, remainingPages[0]);
    /* local1: (10 - 40 => 0) + 5 - 5 */
    EXPECT_EQ((uint64_t)0, remainingPages[1]);
    FreeProcessAttrArrays(&attr);
    free(pairRequests);
}

TEST_F(ManageTest, TestDistributeActcDataPreservesWindowFreq)
{
    ProcessAttr attr = {};
    struct ProcessMemBitmap pmb = {};
    ActcData data[2] = {};

    attr.type = PROCESS_TYPE;
    data[0].freq = 3;
    data[0].prior = 5;
    data[1].freq = 250;
    data[1].prior = 10;
    pmb.nrPages[1] = 2;

    // 普通进程保留原始窗口频次，不与 prior 合成。
    DistributeActcData(&attr, &pmb, data);
    EXPECT_EQ(data, attr.scanAttr.actcData[1]);
    EXPECT_EQ((uint8_t)3, data[0].freq);
    EXPECT_EQ((uint8_t)250, data[1].freq);
}
