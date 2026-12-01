#!/bin/sh
# Compiles the Kotlin sources that do not need the AndroidX UI stack, using a
# standalone Kotlin compiler fetched from Maven Central. This is a narrower
# check than `./gradlew assembleDebug`, but it catches Kotlin type errors
# without Gradle, AGP or Google Maven — which a locked-down network may block.
#
#   ANDROID_SDK_ROOT=$HOME/android-sdk ./android/scripts/check_kotlin.sh
#
# What it needs:
#   - a JDK 17+ (javac) and android.jar from the SDK (platforms/android-34);
#   - the Kotlin compiler and its dependencies, downloaded once into
#     $KT_CACHE (default /tmp/wanyi-kotlin).
# AndroidX (Compose, lifecycle) comes from Google Maven, which this script
# does not reach; AgentSession.kt compiles against small stubs of ViewModel,
# StateFlow and Handler written below. MainActivity.kt needs real Compose and
# is not covered here.
#
# Exit 1 on any compile error.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
SRC="$ROOT/android/app/src/main/java/com/wanyi/agent"
SDK=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/android-sdk}}
ANDROID_JAR="$SDK/platforms/android-34/android.jar"
KT_CACHE=${KT_CACHE:-/tmp/wanyi-kotlin}
MAVEN=https://repo.maven.apache.org/maven2

[ -f "$ANDROID_JAR" ] || { echo "check_kotlin: no $ANDROID_JAR" >&2; exit 1; }
JAVAC=${JAVAC:-javac}
command -v "$JAVAC" >/dev/null 2>&1 || { echo "check_kotlin: javac not found" >&2; exit 1; }

mkdir -p "$KT_CACHE"
fetch() {  # fetch <path under maven2>
    f="$KT_CACHE/$(basename "$1")"
    [ -s "$f" ] || curl -sS --retry 3 --max-time 300 -o "$f" "$MAVEN/$1"
}
fetch org/jetbrains/kotlin/kotlin-compiler-embeddable/2.0.20/kotlin-compiler-embeddable-2.0.20.jar
fetch org/jetbrains/kotlin/kotlin-stdlib/2.0.20/kotlin-stdlib-2.0.20.jar
fetch org/jetbrains/kotlin/kotlin-reflect/1.6.10/kotlin-reflect-1.6.10.jar
fetch org/jetbrains/kotlin/kotlin-script-runtime/2.0.20/kotlin-script-runtime-2.0.20.jar
fetch org/jetbrains/kotlin/kotlin-daemon-embeddable/2.0.20/kotlin-daemon-embeddable-2.0.20.jar
fetch org/jetbrains/intellij/deps/trove4j/1.0.20200330/trove4j-1.0.20200330.jar
fetch org/jetbrains/annotations/13.0/annotations-13.0.jar
fetch org/jetbrains/kotlinx/kotlinx-coroutines-core-jvm/1.6.4/kotlinx-coroutines-core-jvm-1.6.4.jar
fetch org/jetbrains/intellij/deps/intellij-core/213.7172.25/intellij-core-213.7172.25.jar

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
COMPILER_CP=$(ls "$KT_CACHE"/*.jar | paste -sd: -)

echo "check_kotlin: compiling the Java boundary first"
"$JAVAC" -d "$WORK/java" $(find "$SRC" -name '*.java') >/dev/null

# Minimal AndroidX/coroutine stand-ins for the ViewModel and flow types that
# AgentSession.kt uses; their real signatures are checked by Gradle.
mkdir -p "$WORK/stub/androidx/lifecycle" "$WORK/stub/kotlinx/coroutines/flow" "$WORK/stub/android/os"
cat > "$WORK/stub/androidx/lifecycle/ViewModel.java" <<'EOF'
package androidx.lifecycle;
public abstract class ViewModel { protected void onCleared() {} }
EOF
cat > "$WORK/stub/kotlinx/coroutines/flow/Flow.java" <<'EOF'
package kotlinx.coroutines.flow;
public interface Flow<T> {}
EOF
cat > "$WORK/stub/kotlinx/coroutines/flow/StateFlow.java" <<'EOF'
package kotlinx.coroutines.flow;
public interface StateFlow<T> extends Flow<T> {}
EOF
cat > "$WORK/stub/kotlinx/coroutines/flow/MutableStateFlow.java" <<'EOF'
package kotlinx.coroutines.flow;
public interface MutableStateFlow<T> extends StateFlow<T> { void setValue(T value); }
EOF
cat > "$WORK/stub/android/os/Handler.java" <<'EOF'
package android.os;
public class Handler { public Handler(Looper looper) {} public boolean post(Runnable r) { return true; } }
EOF
cat > "$WORK/stub/android/os/Looper.java" <<'EOF'
package android.os;
public final class Looper { public static Looper getMainLooper() { return null; } }
EOF
"$JAVAC" -cp "/$KT_CACHE/kotlin-stdlib-2.0.20.jar:$ANDROID_JAR" -d "$WORK/stub-out" \
    $(find "$WORK/stub" -name '*.java') >/dev/null

echo "check_kotlin: compiling the Kotlin sources (no Compose)"
java -cp "$COMPILER_CP" org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -no-stdlib -no-reflect \
    -cp "$KT_CACHE/kotlin-stdlib-2.0.20.jar:$KT_CACHE/kotlinx-coroutines-core-jvm-1.6.4.jar:$WORK/java:$WORK/stub-out:$ANDROID_JAR" \
    -d "$WORK/kotlin" \
    "$SRC/AgentSession.kt" "$SRC/NotificationSource.kt" "$SRC/Composer.kt" "$SRC/AppSettings.kt" 2>&1 \
    | grep -v '^warning: unable to find' || true
if [ ! -f "$WORK/kotlin/com/wanyi/agent/AgentSession.class" ]; then
    echo "check_kotlin: AgentSession.kt did not compile" >&2
    exit 1
fi

echo "check_kotlin: running the composer checks"
java -cp "$COMPILER_CP" org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -no-stdlib -no-reflect -cp "$KT_CACHE/kotlin-stdlib-2.0.20.jar" \
    -d "$WORK/composer" \
    "$SRC/Composer.kt" "$ROOT/android/app/src/test/java/com/wanyi/agent/ComposerCheck.kt" 2>&1 \
    | grep -v '^warning: unable to find' || true
java -cp "$WORK/composer:$KT_CACHE/kotlin-stdlib-2.0.20.jar" com.wanyi.agent.ComposerCheck \
    || { echo "check_kotlin: composer checks failed" >&2; exit 1; }

echo "check_kotlin: OK (MainActivity.kt and the Compose screens need real Compose; not covered)"
