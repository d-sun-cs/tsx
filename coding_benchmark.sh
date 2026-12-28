#!/bin/bash

legacy=false
if [[ "$1" == --redis ]]; then legacy=true; shift; fi
if [[ "$1" == "-h" || "$1" == "--help" ]]; then
    echo "Usage: $0 [--redis] [chunk-size-in-KB] <test-count> [k] [m]"
    exit 0
fi

CHUNK_SIZE_KB=${1:-2048}
TEST_COUNT=${2:-4000}
K=${3:-8}  # Default k=8
M=${4:-3}  # Default m=3
TOTAL_CHUNKS=$((K + M))

case "$M" in
    4) fasttt=tsx4 ;;
    2) fasttt=tsx2 ;;
    *) fasttt=tsx ;;
esac
if [[ $fasttt != tsx ]] && ! $legacy; then
    echo "Historical $fasttt requires --redis. Use m=3 for inline tails." >&2
    exit 2
fi
PLUGINS=("$fasttt" isa isa jerasure)
TECHNIQUES=("" "-P technique=reed_sol_van" "-P technique=cauchy" "-P technique=cauchy_good")
if $legacy && [[ $fasttt == tsx ]]; then
    TECHNIQUES[0]="-P mode=fasttt-redis"
fi

# 指定要擦除的块索引
ERASED_IDX=(0)

# 计算 buffer size
BUFFER_SIZE=$((CHUNK_SIZE_KB * K * 1024))

current_dir=$(pwd)

if [[ ! $current_dir =~ /ceph/src/erasure-code/tsx$ ]]; then
    echo "please change directory to ceph/src/erasure-code/tsx to run this script"
    exit 1
fi

CEPH_BUILD=$(cd ../../../build && pwd)

export LD_LIBRARY_PATH=$CEPH_BUILD/lib:$LD_LIBRARY_PATH

cd "$CEPH_BUILD"
# Retain public API timing and the same ISA-L width as the main TSX experiment.
ninja ceph_erasure_code_benchmark_tsx "ec_$fasttt" ec_jerasure || exit 1
bench="$CEPH_BUILD/bin/ceph_erasure_code_benchmark_tsx --erasure-code-dir $CEPH_BUILD/lib --public"

# 测试命令
echo "-------------------------------------------"
echo "Chunk size: ${CHUNK_SIZE_KB}KB"
echo "Buffer size: $((CHUNK_SIZE_KB * K))KB"
echo "Test count: $TEST_COUNT"
echo "K: $K"
echo "M: $M"  # 新增 M 值输出

run_test() {
    local description=$1
    local command=$2

    echo "$description"
    output=$($command)
    echo "$output"

    # 提取时间和总量
    time=$(echo "$output" | grep -oP '^\d+\.\d+')
    total_kb=$(echo "$output" | grep -oP '\d+$')

    if [[ -n "$time" && -n "$total_kb" ]]; then
        throughput=$(python3 -c "print(round($total_kb / 1024 / $time, 2))")
        gbps=$(python3 -c "print('{:.2f}'.format($throughput / 1024))")
        echo "Throughput: ${throughput} MB/s (${gbps} GB/s)"
    else
        echo "Failed to calculate throughput for $description"
    fi
}

# 在正式测试前进行预热
warmup_test() {
    local plugin=$1
    local technique=$2
    local cmd="$bench -p $plugin"
    cmd+=" $technique"
    cmd+=" -P k=$K -P m=$M -s $BUFFER_SIZE -i 2"  # 修改 m=3 -> m=$M
    $cmd > /dev/null 2>&1
    cmd="$bench -e 1 -w decode -p $plugin"
    cmd+=" $technique"
    cmd+=" -P k=$K -P m=$M -s $BUFFER_SIZE -i 2 --erased 0"  # 修改 m=3 -> m=$M
    $cmd > /dev/null 2>&1
}

for i in "${!PLUGINS[@]}"; do
    warmup_test "${PLUGINS[$i]}" "${TECHNIQUES[$i]}"
done

# 恢复正常测试部分

# 拼接 --erased 参数
ERASED_ARGS=""
for idx in "${ERASED_IDX[@]}"; do
    ERASED_ARGS+=" --erased $idx"
done

echo "-------------------------------------------"
for i in "${!PLUGINS[@]}"; do
    plugin="${PLUGINS[$i]}"
    technique="${TECHNIQUES[$i]}"
    # encode
    label=$plugin
    if [[ $plugin == isa ]]; then label="isa-${technique#*=}"; fi
    desc="$label encode"
    cmd="$bench -p $plugin"
    cmd+=" $technique"
    cmd+=" -P k=$K -P m=$M -s $BUFFER_SIZE -i $TEST_COUNT"  # 修改 m=3 -> m=$M
    run_test "$desc" "$cmd"
    # decode
    desc="$label decode"
    cmd="$bench -e ${#ERASED_IDX[@]} -w decode -p $plugin"
    cmd+=" $technique"
    cmd+=" -P k=$K -P m=$M -s $BUFFER_SIZE -i $TEST_COUNT $ERASED_ARGS"  # 修改 m=3 -> m=$M
    run_test "$desc" "$cmd"
    echo "-------------------------------------------"
done

cd "$current_dir"

echo "All tests completed successfully!"