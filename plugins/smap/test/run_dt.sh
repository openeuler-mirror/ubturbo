#!/bin/bash
# ***********************************************************************
# Description: smap run dt script
# ***********************************************************************

set -euo pipefail

remove_static()
{
    local dir=$1
    find ${dir} -type f -name "*.c" | xargs -i sed -i "s/\bstatic\b//g" {}
}

remove_inline()
{
    local dir=$1
    find ${dir} -type f -name "*.c" | xargs -i sed -i "s/\binline\b//g" {}
}

rename_class()
{
    local dir=$1
    find ${dir} -type f -name "*.c" | xargs -i sed -i "s/\bclass\b/class_stub/g" {}
}

rename_min()
{
    local dir=$1
    find ${dir} -type f -name "*.c" | xargs -i sed -i "s/\bmin\b/min_stub/g" {}
}

replace_string() {
    filename="$1"
    search_string="$2"
    replace_string="$3"
    replace_without_exist="${4:-true}"

    count=$(grep -c "$replace_string" "$filename" || true)
    if [ $count -gt 0 ]; then
        if [[ "$replace_without_exist" == "true" ]]; then
            return 0
        fi
    fi

    sed -i "s/\b$search_string\b/$replace_string/g" "$filename"
}

add_extern()
{
    local dir=$1
    local header_files=""
    local lineno=""
    local tmp=""

    (grep -rn -E '^extern "C"' --include="*.h" ${dir} || echo "1") > tmp
    if [ "$(cat tmp)" = "1" ]; then
        echo "none" > skip_files
    else
        cat tmp | cut -f1 -d: --output-delimiter="\n" > skip_files
    fi
    if [ "$(cat skip_files)" = "none" ]; then
        header_files=$(find ${dir} -type f -name "*.h")
    else
        header_files=$(find ${dir} -type f -name "*.h" | grep -vFf skip_files)
    fi
    for f in ${header_files}
    do
        sed -i -r '0,/^\w/s/(^\w.*$)/#ifdef __cplusplus\nextern "C" {\n#endif\n\1/' ${f}
        # 如果第一段sed未匹配到^\w行(文件无\w开头的行),则跳过插入闭合}
        if ! grep -q '^extern "C" {' "${f}"; then
            continue
        fi
        (grep -n -E "^#endif" ${f} || echo "no") > tmp
        if [ "$(cat tmp)" = "no" ]; then
            continue
        fi
        lineno=$(cat tmp | tail -n 1 | cut -f1 -d:)
        sed -i "${lineno}i\#ifdef __cplusplus\n}\n#endif" ${f}
    done
}

add_atomic()
{
    local filedir=$1
    local filename="${1}/user/smap_env.h"
    sed -i '/stdatomic/i\#ifndef __cplusplus' ${filename}
    sed -i '/stdatomic/a\#else\n#include <atomic>\n#define _Atomic(X) std::atomic<X>\n#endif' ${filename}
}

CURRENT_PATH=$(cd "$(dirname "$0")"; pwd)
echo "${CURRENT_PATH:?}"
cd "${CURRENT_PATH:?}"

# 测试依赖来自 Git 子模块，未初始化时 mockcpp 补丁与构建都会失败，提前给出明确提示
if [[ ! -f "${CURRENT_PATH}/3rdparty/mockcpp/CMakeLists.txt" ]]
then
    echo "错误：测试依赖子模块未初始化，请在仓库根目录执行：git submodule update --init --recursive" >&2
    exit 1
fi

DT_SRC_DIR=$CURRENT_PATH/dt_src
if [[ ! -d "$DT_SRC_DIR" ]]
then
  mkdir -p $DT_SRC_DIR
else
    rm -rf ${DT_SRC_DIR}/*
fi
cp -r ${CURRENT_PATH}/../src $DT_SRC_DIR

code_dir=$(cd ${DT_SRC_DIR} && pwd)

remove_static ${code_dir}/src
remove_inline ${code_dir}/src
rename_class ${code_dir}/src
rename_min ${code_dir}/src
add_atomic ${code_dir}/src

replace_string "${code_dir}/src/kernel/scan/access_mmu.c" "walk->private" "walk->private_data" "true"

replace_string "${code_dir}/src/kernel/scan/accessed_bit.c" "walk->private" "walk->private_data" "true"
# hist_ops.c
# migration.c

replace_string "${code_dir}/src/kernel/migrate/coherence_maintain.c" "walk->private" "walk->private_data" "true"
replace_string "${code_dir}/src/kernel/migrate/ham_migration.c" "walk->private" "walk->private_data" "true"
# test/depends/include/linux/pagewalk.h
replace_string "${CURRENT_PATH}/depends/include/linux/pagewalk.h" "private;" "private_data;" "true"

add_extern ${code_dir}/src

set -e

BUILD_DIR=$CURRENT_PATH/build
if [[ ! -d "$BUILD_DIR" ]]
then
    mkdir -p $BUILD_DIR
fi

rm -rf $CURRENT_PATH/build/*

cd $BUILD_DIR || {
    echo "Fatal! Cannot enter $BUILD_DIR."
    exit 1;
}

mock_patch_path=$CURRENT_PATH/3rdparty/mockcpp/mockcpp_support_arm64.patch
if [[ ! -e "$mock_patch_path" ]]
then
    dos2unix $CURRENT_PATH/3rdparty/mockcpp_support_arm64.patch
    cp -r $CURRENT_PATH/3rdparty/mockcpp_support_arm64.patch $CURRENT_PATH/3rdparty/mockcpp
    cd $CURRENT_PATH/3rdparty/mockcpp
    dos2unix src/UnixCodeModifier.cpp
    git apply mockcpp_support_arm64.patch
fi
cd $CURRENT_PATH/build

N_CPUS=$(grep processor /proc/cpuinfo | wc -l)
echo "$N_CPUS processors detected."

CMAKE_CMD="cmake -DCMAKE_BUILD_TYPE=Debug $CURRENT_PATH"
BUILD_CMD="make -j $((N_CPUS-2))"

echo $CMAKE_CMD
$CMAKE_CMD || {
    echo "Failed to configure smap_dt build!"
    exit 1
}
echo
echo "Done configuring smap_dt build"
echo
echo $BUILD_CMD
$BUILD_CMD || {
    echo "Failed to build smap_dt"
    exit 1
}
echo
echo Success

# mockcpp 依赖 4K 内存页对齐（mprotect 修改代码段页属性实现打桩），
# 非 4K 页环境（如鲲鹏 64K 页）下 mprotect 失败会导致测试进程崩溃。
# 此处检测页大小，不兼容时跳过 UT 执行，保证整体流程正常完成，
# 详见仓库根目录 docs/third_party_components.md（mockcpp 兼容性限制）。
UT_PAGE_SIZE="${MOCKCPP_PAGE_SIZE_OVERRIDE:-$(getconf PAGESIZE 2>/dev/null || echo 4096)}"
if [ "${UT_PAGE_SIZE}" != "4096" ]; then
    echo "[SKIP] 当前系统内存页大小为 ${UT_PAGE_SIZE}（非 4K），mockcpp 不兼容，跳过 UT 执行，不影响整体流程；详见仓库根目录 docs/third_party_components.md"
    exit 0
fi

./smap_dt

mkdir -p build/gcovr_report
lcov --d ./ --c --output-file test.info --rc branch_coverage=1 --ignore-errors inconsistent,unused,empty
lcov -e test.info "*/dt_src/src/*" -output-file coverage.info --rc branch_coverage=1 --ignore-errors inconsistent,unused,empty
genhtml --ignore-errors inconsistent,corrupt -o gcovr_report coverage.info --show-details --legend --rc branch_coverage=1
