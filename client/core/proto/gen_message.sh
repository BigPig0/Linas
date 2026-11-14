#!/usr/bin/env bash
# 重新生成 message 的 nanopb 代码（仅当 .proto/.options 变更时执行）。
# 生成物 gen/message.pb.{c,h} 已提交入库，日常编译不依赖本脚本。
set -e
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"            # → Linas
NANOPB_GEN="$(cd "$ROOT/../thirdparty/nanopb/generator" && pwd)"
PROTO_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$PROTO_DIR"
PATH="$NANOPB_GEN:$PATH" python3 "$NANOPB_GEN/protoc" \
    --nanopb_out=gen message.proto
echo "已生成: gen/message.pb.h gen/message.pb.c"
