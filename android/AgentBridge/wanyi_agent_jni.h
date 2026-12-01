// JNI boundary between the app's Java boundary layer and the portable facade
// (platform/android).
//
// The authoritative declarations are com_wanyi_agent_NativeAgent.h, generated
// by javac -h from android/app/src/main/java/com/wanyi/agent/NativeAgent.java.
// That file is committed and used verbatim: the Java class and the C++ symbols
// then cannot disagree, and a signature change fails at build time instead of
// at runtime with UnsatisfiedLinkError.
//
// Regenerate after editing NativeAgent.java (one command, wrapped here only
// for readability): javac -h android/AgentBridge -d /tmp/javac-out
// android/app/src/main/java/com/wanyi/agent/*.java
//
// Threading: every entry point may be called from any thread. Java callbacks
// are delivered by the C++ facade through AgentEngine.Forwarder, which posts
// onto the main thread; nothing here blocks on the core thread.

#pragma once

#include <jni.h>

#include "com_wanyi_agent_NativeAgent.h"
