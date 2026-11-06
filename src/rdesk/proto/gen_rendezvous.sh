#!/usr/bin/env bash
# 重新生成 rendezvous 的 nanopb 代码（仅当 .proto/.options 变更时执行）。
# 生成物 gen/rendezvous.pb.{c,h} 已提交入库，日常编译不依赖本脚本。
set -e
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"     # 代码根目录 .../code
NANOPB_GEN="$ROOT/thirdparty/nanopb/generator"
PROTO_DIR="$(cd "$(dirname "$0")" && pwd)"

PATH="$NANOPB_GEN:$PATH" python3 "$NANOPB_GEN/protoc" \
    --nanopb_out="$PROTO_DIR/gen" rendezvous.proto

echo "已生成: gen/rendezvous.pb.h gen/rendezvous.pb.c"
