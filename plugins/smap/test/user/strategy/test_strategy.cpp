/*
 * Description: smap5.0 user allocation ut code
 */

#include "gtest/gtest.h"
#include "mockcpp/mokc.h"

#include "manage/manage.h"
#include "manage/node_matrix.h"
#include "smap_user_log.h"
#include "strategy/grouped_strategy.h"
#include "strategy/separate_strategy.h"
#include "strategy/strategy.h"

#include "securec.h"

using namespace std;

/* cap=1024 时 mlist 全矩阵约 50MB，超出栈预算；gtest 用例串行执行，共用 BSS 数组 */
static struct MigList g_testMlist[SMAP_MAX_NUMNODES][SMAP_MAX_NUMNODES];

static struct MigList *TestMlist(void)
{
    (void)memset(g_testMlist, 0, sizeof(g_testMlist));
    return &g_testMlist[0][0];
}

class StrategyTest : public ::testing::Test {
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

extern "C" int RunStrategy(ProcessAttr *process, struct MigList *mlist, size_t mlistSize);
extern "C" int PairMigrationStrategy(ProcessAttr *process, struct MigList *mlist);
TEST_F(StrategyTest, TestRunStrategyOne)
{
    size_t mlistSize = NR_LEVEL;
    ProcessAttr process;
    ActcData actcData = {0};
    process.scanAttr.actcData[0] = &actcData;
struct MigList *mlist = TestMlist();
    MOCKER(IsHugeMode).stubs().will(returnValue(true));
    MOCKER(SeparateStrategy).stubs().will(returnValue(0));
    MOCKER(SeparateStrategy).stubs().will(returnValue(0));
    int ret = RunStrategy(&process, mlist, mlistSize);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(StrategyTest, TestRunStrategyTwo)
{
    size_t mlistSize = NR_LEVEL;
    ProcessAttr process;
    ActcData actcData = {0};
    process.scanAttr.actcData[0] = &actcData;
struct MigList *mlist = TestMlist();
    MOCKER(IsHugeMode).stubs().will(returnValue(false));
    MOCKER(SeparateStrategy).stubs().will(returnValue(0));
    MOCKER(SeparateStrategy).stubs().will(returnValue(0));
    int ret = RunStrategy(&process, mlist, mlistSize);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(StrategyTest, TestRunStrategyThree)
{
    size_t mlistSize = 0;
    ProcessAttr process;
struct MigList *mlist = TestMlist();
    MOCKER(SeparateStrategy).stubs().will(returnValue(0));
    MOCKER(SeparateStrategy).stubs().will(returnValue(0));
    int ret = RunStrategy(&process, mlist, mlistSize);
    EXPECT_EQ(-EINVAL, ret);
}

TEST_F(StrategyTest, TestRunStrategyUsesPairMigrationForNormalProcess)
{
    ProcessAttr process = {};
    ActcData actcData = {};
    process.scanAttr.actcData[0] = &actcData;
struct MigList *mlist = TestMlist();
    MOCKER(PairMigrationStrategy).expects(once()).will(returnValue(7));

    EXPECT_EQ(7, RunStrategy(&process, mlist, SMAP_MAX_NUMNODES));
}

TEST_F(StrategyTest, TestRunStrategyKeepsGroupedMigrationIndependent)
{
    ProcessAttr process = {};
    ActcData actcData = {};
    process.scanAttr.actcData[0] = &actcData;
    process.groupPolicy.enabled = true;
struct MigList *mlist = TestMlist();
    MOCKER(GroupedMigrationStrategy).expects(once()).will(returnValue(8));

    EXPECT_EQ(8, RunStrategy(&process, mlist, SMAP_MAX_NUMNODES));
}

extern "C" int snprintf_s(char *strDest, unsigned long destMax, unsigned long count, const char *format, ...);
extern "C" FILE *fopen(const char *__restrict __filename, const char *__restrict __modes);
extern "C" char *fgets(char *__restrict __s, int __n, FILE *__restrict __stream);
extern "C" int fclose(FILE *__stream);
extern "C" int sscanf_s(const char *buffer, const char *format, ...);
TEST_F(StrategyTest, TestGetNrFreePagesByNode)
{
    int nid = 1;
    int ret;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(-1));
    ret = GetNrFreePagesByNode(nid);
    EXPECT_EQ(0, ret);
}

TEST_F(StrategyTest, TestGetNrFreePagesByNodeTwo)
{
    int nid = 1;
    int ret;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(fopen).stubs().will(returnValue(static_cast<FILE *>(nullptr)));
    ret = GetNrFreePagesByNode(nid);
    EXPECT_EQ(0, ret);
}

TEST_F(StrategyTest, TestGetNrFreePagesByNodeThree)
{
    int nid = 1;
    int ret;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    static FILE fake_file;
    MOCKER(fopen).stubs().will(returnValue(&fake_file));
    MOCKER(fgets).stubs().will(returnValue(static_cast<char *>(nullptr)));
    MOCKER(fclose).stubs().will(returnValue(0));
    ret = GetNrFreePagesByNode(nid);
    EXPECT_EQ(0, ret);
}

TEST_F(StrategyTest, TestGetNrFreePagesByNodeFour)
{
    int nid = 1;
    int ret;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    static FILE fake_file;
    MOCKER(fopen).stubs().will(returnValue(&fake_file));
    MOCKER(fgets).stubs().will(returnValue(static_cast<char *>("1"))).then(returnValue((static_cast<char *>(nullptr))));
    MOCKER(fclose).stubs().will(returnValue(-1));
    ret = GetNrFreePagesByNode(nid);
    EXPECT_EQ(0, ret);
}

TEST_F(StrategyTest, TestGetNrFreeHugePagesByNode)
{
    int nid = 1;
    int ret;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(-1));
    ret = GetNrFreeHugePagesByNode(nid);
    EXPECT_EQ(0, ret);
}

TEST_F(StrategyTest, TestGetNrFreeHugePagesByNodeTwo)
{
    int nid = 1;
    int ret;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(fopen).stubs().will(returnValue(static_cast<FILE *>(nullptr)));
    ret = GetNrFreeHugePagesByNode(nid);
    EXPECT_EQ(0, ret);
}

TEST_F(StrategyTest, TestGetNrFreeHugePagesByNodeThree)
{
    int nid = 1;
    int ret;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    static FILE fake_file;
    MOCKER(fopen).stubs().will(returnValue(&fake_file));
    MOCKER(fgets).stubs().will(returnValue(static_cast<char *>(nullptr)));
    MOCKER(fclose).stubs().will(returnValue(0));
    ret = GetNrFreeHugePagesByNode(nid);
    EXPECT_EQ(0, ret);
}

TEST_F(StrategyTest, TestGetNrFreeHugePagesByNodeFour)
{
    int nid = 1;
    int ret;
    static FILE fake_file;
    MOCKER((int (*)(char *, unsigned long, unsigned long, char const *, void *))snprintf_s)
        .stubs()
        .will(returnValue(0));
    MOCKER(fopen).stubs().will(returnValue(&fake_file));
    MOCKER(fgets).stubs().will(returnValue(static_cast<char *>("1")));
    MOCKER((int (*)(char const *, char const *, void *))sscanf_s).stubs().will(returnValue(0));
    MOCKER(fclose).stubs().will(returnValue(-1));
    ret = GetNrFreeHugePagesByNode(nid);
    EXPECT_EQ(0, ret);
}
