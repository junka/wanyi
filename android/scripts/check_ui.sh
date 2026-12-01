#!/bin/sh
# Type-checks the Compose UI against the real AndroidX/Compose jars, without
# Gradle. Google Maven serves the AARs (only its index returns 404), so this
# works where a Gradle distribution cannot be downloaded.
#
#   ANDROID_SDK_ROOT=$HOME/android-sdk ./android/scripts/check_ui.sh
#
# What it does:
#   1. fetches the Compose/lifecycle/activity AARs into $AX_CACHE and unpacks
#      their classes.jar;
#   2. compiles the Java boundary and the non-Compose Kotlin (via
#      check_kotlin.sh's compiler cache);
#   3. runs kotlinc over every Kotlin source with those jars on the classpath
#      and reports FRONTEND errors (unresolved symbols, type errors), which is
#      what catches real mistakes in the UI code.
#
# It cannot run code generation: @Composable functions need the Compose
# compiler plugin, and the plugin only loads inside a non-embeddable kotlinc
# (the embeddable distribution relocates the Kotlin classes it links against).
# So the pass criterion is "no frontend errors"; a backend crash mentioning
# ComposePluginRegistrar or "Couldn't inline method call" is expected and is
# filtered out. Gradle's `assembleDebug` remains the only full check.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
SRC="$ROOT/android/app/src/main/java"
SDK=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/android-sdk}}
ANDROID_JAR="$SDK/platforms/android-34/android.jar"
KT_CACHE=${KT_CACHE:-/tmp/wanyi-kotlin}
AX_CACHE=${AX_CACHE:-/tmp/wanyi-androidx}
GOOGLE=https://dl.google.com/dl/android/maven2
MAVEN=https://repo.maven.apache.org/maven2

[ -f "$ANDROID_JAR" ] || { echo "check_ui: no $ANDROID_JAR" >&2; exit 1; }
mkdir -p "$KT_CACHE" "$AX_CACHE/jars"

# --- Kotlin compiler (reused by check_kotlin.sh) ---------------------------
fetch_kt() { f="$KT_CACHE/$(basename "$1")"; [ -s "$f" ] || curl -sS --retry 3 --max-time 300 -o "$f" "$MAVEN/$1"; }
fetch_kt org/jetbrains/kotlin/kotlin-compiler-embeddable/2.0.20/kotlin-compiler-embeddable-2.0.20.jar
fetch_kt org/jetbrains/kotlin/kotlin-stdlib/2.0.20/kotlin-stdlib-2.0.20.jar
fetch_kt org/jetbrains/kotlin/kotlin-reflect/1.6.10/kotlin-reflect-1.6.10.jar
fetch_kt org/jetbrains/kotlin/kotlin-script-runtime/2.0.20/kotlin-script-runtime-2.0.20.jar
fetch_kt org/jetbrains/kotlin/kotlin-daemon-embeddable/2.0.20/kotlin-daemon-embeddable-2.0.20.jar
fetch_kt org/jetbrains/intellij/deps/trove4j/1.0.20200330/trove4j-1.0.20200330.jar
fetch_kt org/jetbrains/annotations/13.0/annotations-13.0.jar
fetch_kt org/jetbrains/kotlinx/kotlinx-coroutines-core-jvm/1.6.4/kotlinx-coroutines-core-jvm-1.6.4.jar
fetch_kt org/jetbrains/intellij/deps/intellij-core/213.7172.25/intellij-core-213.7172.25.jar
COMPILER_CP=$(ls "$KT_CACHE"/*.jar | paste -sd: -)

# --- AndroidX / Compose closure --------------------------------------------
# AARs hold classes.jar; the plain jars are used as-is. Missing optional
# artifacts (e.g. a KMP metadata jar with no classes) are harmless here.
ax() {  # ax <group path>/<artifact>/<version>/<file> <repo>
    path="$1"; repo="${2:-$GOOGLE}"; f=$(basename "$path")
    [ -s "$AX_CACHE/jars/$f" ] && return 0
    curl -sS --retry 2 --max-time 300 -o "$AX_CACHE/$f" "$repo/$path" || return 0
    case "$f" in
        *.aar) d="$AX_CACHE/x/${f%.aar}"; mkdir -p "$d"
               unzip -q -o "$AX_CACHE/$f" classes.jar -d "$d" 2>/dev/null &&
                   cp "$d/classes.jar" "$AX_CACHE/jars/${f%.aar}.jar" ;;
        *.jar) [ -s "$AX_CACHE/$f" ] && cp "$AX_CACHE/$f" "$AX_CACHE/jars/$f" ;;
    esac
}

for a in \
    androidx/compose/ui/ui-android/1.7.0/ui-android-1.7.0.aar \
    androidx/compose/ui/ui-graphics-android/1.7.0/ui-graphics-android-1.7.0.aar \
    androidx/compose/ui/ui-text-android/1.7.0/ui-text-android-1.7.0.aar \
    androidx/compose/ui/ui-unit-android/1.7.0/ui-unit-android-1.7.0.aar \
    androidx/compose/ui/ui-util-android/1.7.0/ui-util-android-1.7.0.aar \
    androidx/compose/ui/ui-tooling-preview-android/1.7.0/ui-tooling-preview-android-1.7.0.aar \
    androidx/compose/runtime/runtime-android/1.7.0/runtime-android-1.7.0.aar \
    androidx/compose/runtime/runtime-saveable-android/1.7.0/runtime-saveable-android-1.7.0.aar \
    androidx/compose/foundation/foundation-android/1.7.0/foundation-android-1.7.0.aar \
    androidx/compose/foundation/foundation-layout-android/1.7.0/foundation-layout-android-1.7.0.aar \
    androidx/compose/animation/animation-android/1.7.0/animation-android-1.7.0.aar \
    androidx/compose/animation/animation-core-android/1.7.0/animation-core-android-1.7.0.aar \
    androidx/compose/material3/material3-android/1.3.0/material3-android-1.3.0.aar \
    androidx/compose/material/material-ripple-android/1.7.0/material-ripple-android-1.7.0.aar \
    androidx/compose/material/material-icons-core-android/1.7.0/material-icons-core-android-1.7.0.aar \
    androidx/activity/activity/1.9.2/activity-1.9.2.aar \
    androidx/activity/activity-ktx/1.9.2/activity-ktx-1.9.2.aar \
    androidx/activity/activity-compose/1.9.2/activity-compose-1.9.2.aar \
    androidx/lifecycle/lifecycle-runtime-android/2.8.6/lifecycle-runtime-android-2.8.6.aar \
    androidx/lifecycle/lifecycle-runtime-compose-android/2.8.6/lifecycle-runtime-compose-android-2.8.6.aar \
    androidx/lifecycle/lifecycle-viewmodel-android/2.8.6/lifecycle-viewmodel-android-2.8.6.aar \
    androidx/lifecycle/lifecycle-viewmodel-compose-android/2.8.6/lifecycle-viewmodel-compose-android-2.8.6.aar \
    androidx/lifecycle/lifecycle-viewmodel-savedstate/2.8.6/lifecycle-viewmodel-savedstate-2.8.6.aar \
    androidx/savedstate/savedstate/1.2.1/savedstate-1.2.1.aar \
    androidx/core/core/1.13.1/core-1.13.1.aar \
    androidx/core/core-ktx/1.13.1/core-ktx-1.13.1.aar \
    androidx/collection/collection/1.4.2/collection-1.4.2.jar \
    androidx/customview/customview/1.0.0/customview-1.0.0.aar \
    androidx/emoji2/emoji2/1.3.0/emoji2-1.3.0.aar \
    androidx/profileinstaller/profileinstaller/1.3.1/profileinstaller-1.3.1.aar \
    androidx/versionedparcelable/versionedparcelable/1.1.1/versionedparcelable-1.1.1.aar \
    androidx/startup/startup-runtime/1.1.1/startup-runtime-1.1.1.aar \
    androidx/tracing/tracing/1.2.0/tracing-1.2.0.aar \
    ; do ax "$a"; done
ax androidx/lifecycle/lifecycle-common-jvm/2.8.6/lifecycle-common-jvm-2.8.6.jar
ax org/jetbrains/kotlinx/kotlinx-coroutines-android/1.8.1/kotlinx-coroutines-android-1.8.1.jar "$MAVEN"

AX=$(ls "$AX_CACHE/jars"/*.jar 2>/dev/null | paste -sd: -)
[ -n "$AX" ] || { echo "check_ui: no AndroidX jars downloaded" >&2; exit 1; }

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

echo "check_ui: compiling the Java boundary"
"${JAVAC:-javac}" -d "$WORK/java" $(find "$SRC" -name '*.java') >/dev/null

echo "check_ui: type-checking the Compose sources"
OUT="$WORK/out.log"
java -cp "$COMPILER_CP" org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -no-stdlib -no-reflect \
    -cp "$KT_CACHE/kotlin-stdlib-2.0.20.jar:$KT_CACHE/kotlinx-coroutines-core-jvm-1.6.4.jar:$AX:$WORK/java:$ANDROID_JAR" \
    -d "$WORK/classes" \
    $(find "$SRC" -name '*.kt') >"$OUT" 2>&1 || true

# Frontend errors are real; the backend failures are the missing Compose
# compiler plugin and are expected here.
FRONTEND=$(grep -E "^[^ ]*\.kt:[0-9]+:[0-9]+: error:" "$OUT" || true)
if [ -n "$FRONTEND" ]; then
    echo "$FRONTEND" >&2
    echo "check_ui: the Compose sources have type errors" >&2
    exit 1
fi
if grep -qE "Couldn't inline method call|ComposePluginRegistrar" "$OUT"; then
    echo "check_ui: frontend OK; codegen needs the Compose plugin (Gradle does that)"
else
    grep -E "error|exception" "$OUT" | head -5 >&2 || true
    echo "check_ui: unexpected compiler output; inspect above" >&2
    exit 1
fi
echo "check_ui: OK"
