#!/bin/bash
# 重建 vendor/rt-thread：官方上游 pinned commit + patches/ 本地补丁
#
# 为什么要脚本：RT-Thread 官方源码不进本仓库（避免第三方代码混入我们的提交历史），
# 但构建必须用它；这个脚本把"拿官方代码 + 打我们的补丁"固化成一条命令。
#
# 用法：
#   bash scripts/bootstrap-vendor.sh              # 重建/更新 vendor/rt-thread
#   VENDOR_QUIET=1 bash scripts/bootstrap-vendor.sh
#
# 环境变量：
#   UPSTREAM_URL  默认 https://github.com/RT-Thread/rt-thread.git
#   UPSTREAM_SHA  默认见 patches/UPSTREAM.md 的 pinned commit
#
# 历史教训（2026-12-13）：浅克隆后直接 checkout pinned SHA 必败——depth 1 的
# 对象库里没有那个 commit。正法=先 fetch 指定 SHA 再 checkout FETCH_HEAD。
set -e

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
VENDOR="$ROOT/vendor/rt-thread"
PATCHES="$ROOT/patches"

UPSTREAM_URL=${UPSTREAM_URL:-https://github.com/RT-Thread/rt-thread.git}
UPSTREAM_SHA=${UPSTREAM_SHA:-2900deb4fe7fff6bbb4b795cdbb71021a4c7835b}

say() { [ -n "$VENDOR_QUIET" ] || echo "[vendor] $*"; }

if [ -d "$VENDOR/.git" ] || [ -f "$VENDOR/.git" ]; then
    say "vendor/rt-thread 已存在，执行更新"
    git -C "$VENDOR" remote set-url origin "$UPSTREAM_URL" 2>/dev/null || \
        git -C "$VENDOR" remote add origin "$UPSTREAM_URL"
else
    rm -rf "$VENDOR"
    say "初始化空仓库（.git init + remote，避免 clone 全量 ref）"
    mkdir -p "$(dirname "$VENDOR")"
    git init -q "$VENDOR"
    git -C "$VENDOR" remote add origin "$UPSTREAM_URL"
fi

say "fetch pinned commit $UPSTREAM_SHA（--depth 1）"
git -C "$VENDOR" fetch -q --depth 1 origin "$UPSTREAM_SHA"
git -C "$VENDOR" checkout -q --detach FETCH_HEAD

say "应用本地补丁"
for p in "$PATCHES"/[0-9]*.patch; do
    [ -e "$p" ] || continue
    if git -C "$VENDOR" apply --check "$p" 2>/dev/null; then
        git -C "$VENDOR" apply "$p"
        say "  applied $(basename "$p")"
    elif git -C "$VENDOR" apply --reverse --check "$p" 2>/dev/null; then
        say "  already applied: $(basename "$p")"
    else
        echo "[vendor] ERROR: 补丁冲突 $(basename "$p")" >&2
        exit 1
    fi
done

say "完成：$VENDOR"
say "回到 bsp/w800 执行： scons -j4"