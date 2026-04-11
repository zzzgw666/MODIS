#!/bin/bash

# ===================== 配置项（按需修改）=====================
# 服务端进程名 【Redis 专用】
PROGRAM_NAME="redis-server"
# 采样时间(秒)
SAMPLE_TIME=30
# 采样频率 Hz
SAMPLE_FREQ=3000
# 输出svg
OUTPUT_SVG="redis_oncpu.svg"
# FlameGraph 路径
FLAMEGRAPH_DIR="./FlameGraph"
# 客户端压测命令
# CLIENT_CMD="./../redis_batch_send_client -m inc -c 1000000 -p 6379 -pip 1"
CLIENT_CMD="./../redis_single_send_client -m inc -c 1000000 -p 6379"
# 你的sudo密码
SUDO_PWD="123456"
# ============================================================

# 全局保存客户端 PID
CLIENT_PID=""

# ============ 核心：Ctrl+C 强制杀死所有进程 ============
cleanup() {
    echo -e "\n🛑 正在强制停止所有进程..."
    
    # 杀死 perf
    echo $SUDO_PWD | sudo -S killall -9 perf 2>/dev/null
    
    # 杀死客户端（强制 SIGKILL，绝对能杀死）
    if [ -n "$CLIENT_PID" ]; then
        kill -9 $CLIENT_PID 2>/dev/null
        echo "✅ 客户端已强制停止"
    fi
    
    echo "✅ 所有进程已清理干净！"
    exit 0
}
trap cleanup SIGINT SIGTERM

# 查找服务端 PID
echo "🔍 查找服务端进程 $PROGRAM_NAME ..."
PID=$(pgrep -f "$PROGRAM_NAME")
if [ -z "$PID" ]; then
    echo "❌ 错误：未找到服务端进程！"
    exit 1
fi

echo "✅ 找到服务端 PID: $PID"
echo "🚀 启动客户端压测命令: $CLIENT_CMD"

# 启动客户端
$CLIENT_CMD &
CLIENT_PID=$!
echo "✅ 客户端 PID: $CLIENT_PID"

# 等待 0.5s
sleep 0.5

# 开始采样
echo "📊 开始采样（频率：$SAMPLE_FREQ Hz，时长：$SAMPLE_TIME 秒）"
echo $SUDO_PWD | sudo -S perf record -F $SAMPLE_FREQ -p "$PID" -g -o perf.data -- sleep $SAMPLE_TIME

# ===================== 采样完立刻生成火焰图 =====================
echo -e "\n🔥 采样完成，正在生成火焰图..."
echo $SUDO_PWD | sudo -S perf script -i perf.data | \
    ${FLAMEGRAPH_DIR}/stackcollapse-perf.pl | \
    ${FLAMEGRAPH_DIR}/flamegraph.pl > "$OUTPUT_SVG"

rm -f perf.data
echo "🎉 火焰图已生成：$OUTPUT_SVG"

# 最后等客户端自然结束
echo -e "\n⌛ 等待客户端执行完毕..."
wait $CLIENT_PID

echo -e "\n✅ 全部执行完成！"