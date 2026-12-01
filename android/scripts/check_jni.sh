#!/bin/sh
# Checks that the Java boundary, its javac-generated JNI header, and the C++ JNI
# implementation all agree, without needing Android Studio or Gradle.
#
#   ./android/scripts/check_jni.sh
#
# What it does:
#   1. compiles the Java boundary layer with javac -h, regenerating the
#      authoritative header into a temp dir;
#   2. diffs it against the committed android/AgentBridge/com_wanyi_agent_NativeAgent.h;
#   3. compiles the C++ JNI layer against that header, for the host and (when
#      the NDK is present) for arm64-v8a.
#
# Exit 1 on any mismatch or compile error. Needs a JDK 17+ with javac.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
JAVA_SRC="$ROOT/android/app/src/main/java"
BRIDGE="$ROOT/android/AgentBridge"
COMMITTED="$BRIDGE/com_wanyi_agent_NativeAgent.h"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

JAVAC=${JAVAC:-javac}
if ! command -v "$JAVAC" >/dev/null 2>&1; then
    echo "check_jni: javac not found (set JAVAC=... or install a JDK)" >&2
    exit 1
fi
JAVA_HOME_DIR=$(dirname "$(dirname "$(readlink -f "$(command -v "$JAVAC")")")")

# jni_md.h and the NDK's prebuilt toolchain both live in a per-host directory.
case "$(uname -s)" in
    Darwin) JNI_MD_DIR=darwin; NDK_HOST=darwin-x86_64 ;;
    *)      JNI_MD_DIR=linux;  NDK_HOST=linux-x86_64 ;;
esac

echo "check_jni: compiling the Java boundary"
"$JAVAC" -h "$WORK/jni" -d "$WORK/classes" \
    $(find "$JAVA_SRC" -name '*.java') >/dev/null

GENERATED="$WORK/jni/com_wanyi_agent_NativeAgent.h"
if [ ! -f "$GENERATED" ]; then
    echo "check_jni: javac produced no header; is NativeAgent.java missing?" >&2
    exit 1
fi
if ! diff -u "$COMMITTED" "$GENERATED" >"$WORK/header.diff"; then
    echo "check_jni: the committed JNI header is stale. Run:" >&2
    echo "  javac -h android/AgentBridge -d /tmp/javac-out" \
         "$JAVA_SRC/com/wanyi/agent/*.java" >&2
    sed -n '1,60p' "$WORK/header.diff" >&2
    exit 1
fi
echo "check_jni: header matches NativeAgent.java"

JNI_CXX="$BRIDGE/wanyi_agent_jni.cpp"
include_dirs="-I$ROOT/include -I$ROOT/platform/android -I$ROOT/platform/link
 -I$ROOT/platform/linux -I$ROOT/platform/claude -I$ROOT/platform/openai
 -I$ROOT/platform/http -I$ROOT/platform/sqlite -I$BRIDGE"
# shellcheck disable=SC2086
set -- -std=gnu++17 -c -Wall -Wextra -Werror -fPIC \
    -DWANYI_WITH_ANDROID=1 -DWANYI_WITH_LINK=1 \
    $include_dirs

if command -v g++ >/dev/null 2>&1; then
    echo "check_jni: compiling for the host"
    # shellcheck disable=SC2086
    # The host has no jni.h of its own: use the JDK's.
    g++ "$@" -I"$JAVA_HOME_DIR/include" -I"$JAVA_HOME_DIR/include/$JNI_MD_DIR" \
        "$JNI_CXX" -o "$WORK/jni_host.o"
fi

NDK=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
if [ -n "$NDK" ] && [ -x "$NDK/toolchains/llvm/prebuilt/$NDK_HOST/bin/clang++" ]; then
    N="$NDK/toolchains/llvm/prebuilt/$NDK_HOST"
    echo "check_jni: cross-compiling for arm64-v8a"
    # jni.h comes from the NDK sysroot here, the header the app really builds
    # against (its JNIInvokeInterface differs from the JDK's).
    # shellcheck disable=SC2086
    "$N/bin/clang++" --target=aarch64-none-linux-android26 --sysroot="$N/sysroot" \
        -O2 "$@" "$JNI_CXX" -o "$WORK/jni_arm64.o"
    count=$("$N/bin/llvm-nm" --defined-only "$WORK/jni_arm64.o" | grep -c "T Java_com_wanyi_agent_NativeAgent_")
    if [ "$count" -ne 30 ]; then
        echo "check_jni: expected 30 exported JNI symbols, found $count" >&2
        exit 1
    fi
    echo "check_jni: 30 JNI symbols exported for arm64-v8a"
else
    echo "check_jni: ANDROID_NDK_HOME unset or NDK missing; skipped the arm64 build"
fi

echo "check_jni: OK"
