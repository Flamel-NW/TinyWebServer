#!/usr/bin/env bash
# 从 README 读取实际示例。用替身验证命令顺序、工作目录和原始退出码，避免递归启动 CTest。
set -u
readme=$1
work=$(mktemp -d) || exit 1
build_dir="$work/build with spaces"
mkdir -p "$build_dir/Debug" "$build_dir/Release" || exit 1
trap 'rmdir "$build_dir/Debug" "$build_dir/Release" "$build_dir" "$work"' EXIT

example() {
    awk -v needle="$1" '
        /^```bash$/ { active = 1; block = ""; next }
        /^```$/ {
            if (active && index(block, needle)) { printf "%s", block; exit }
            active = 0
        }
        active { block = block $0 ORS }
    ' "$readme"
}

run_example() (
    local snippet=$1 failure=$2 cpp_build=$build_dir
    cd "$work" || exit 1
    # 仅使用 Bash 内建命令和下面的替身，避免示例改动时意外调用系统构建工具。
    local PATH=$work
    record() {
        printf '%s ' "$1"
        if [[ $1 == "$failure" ]]; then return 37; fi
    }
    mktemp() { printf '%s\n' "$build_dir"; }
    cmake() {
        if [[ $1 == -S && $2 == . && $3 == -B && $4 == "$build_dir/$mode" &&
              $5 == "-DCMAKE_BUILD_TYPE=$mode" ]]; then
            record "configure-$mode"
        elif [[ $1 == --build && $2 == "$build_dir/$mode" ]]; then
            record "build-$mode"
        else
            return 1
        fi
    }
    ctest() {
        [[ $PWD == "$build_dir/"* && $* != *--test-dir* && $* == *--output-on-failure* ]] || return 1
        if [[ $* == *"-R queue_|log_"* ]]; then
            record "logs-${PWD##*/}"
        else
            record "test-${PWD##*/}"
        fi
    }
    python3() {
        [[ $# == 4 && $1 == -B && $2 == tests/database_integration.py &&
           $3 == "$build_dir/$mode/TinyWebServer" && $4 == --full ]] || return 1
        record "integration-$mode"
    }

    # 调用方未开启 errexit。示例失败后仍应能继续执行，且工作目录不变。
    source <(printf '%s\n' "$snippet")
    status=$?
    [[ $PWD == "$work" && $cpp_build == "$build_dir" ]] || exit 1
    printf 'done'
    exit "$status"
)

check_example() {
    local snippet expected="" step output status
    snippet=$(example "$1")
    shift
    [[ -n $snippet ]] || { echo "缺少 README 验证示例" >&2; exit 1; }
    for step in "$@" success; do
        if [[ $step != success ]]; then expected+="$step "; fi
        output=$(run_example "$snippet" "$step")
        status=$?
        if [[ $output != "${expected}done" ]] ||
           [[ $step == success && $status != 0 ]] || [[ $step != success && $status != 37 ]]; then
            echo "README 验证失败，步骤 $step，退出码 $status，调用顺序 $output" >&2
            exit 1
        fi
    done
}

check_example 'cmake -S' configure-Debug build-Debug test-Debug configure-Release build-Release test-Release
check_example 'tests/database_integration.py' integration-Debug integration-Release
check_example 'queue_|log_' logs-Debug
