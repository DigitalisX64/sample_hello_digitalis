/*
 * Copyright (C) 2026 utzcoz
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// A guest app hooking its own JNI dispatch table.
//
// A JNIEnv is barely more than a pointer to a JNINativeInterface, a table of
// ~230 function pointers. Replacing an entry in that table is how real SDKs
// (Kuaishou's libweapon, among others) watch or filter every JNI call an app
// makes, and on a real arm64 device it is unremarkable: the hook and everything
// that dispatches through the table are the same instruction set.
//
// Under translation it is only safe if the guest has its own copy of the table.
// Host code in the same process dispatches through a JNIEnv too -- libhwui's
// SkJavaOutputStream::write calls functions->CallVoidMethodV to push each chunk
// of a Bitmap.compress() into a Java OutputStream -- so if the guest's env
// points at the host runtime's live table, a hook written there sends host
// callers into guest code. The host then fetches arm64 instructions from a page
// it cannot execute: SIGSEGV with pc == si_addr and si_code == SEGV_ACCERR, no
// ART frame between the host caller and the guest hook.
//
// So this sample hooks CallVoidMethodV -- the entry libhwui uses, reached
// through the inline JNIEnv::CallVoidMethod -- and then asks for both halves of
// the contract:
//
//   1. the guest's own CallVoidMethod goes through the hook, which chains to the
//      saved original and reaches Java;
//   2. Bitmap.compress(), whose host-side encoder dispatches the same table slot
//      from host code, still produces a JPEG.
//
// Without a guest-private table, (2) takes the process down. The hook stays
// installed for the life of the process on purpose: the point is that host JNI
// dispatch is unaffected by it, not that it can be removed in time.

#include <jni.h>
#include <sys/mman.h>
#include <unistd.h>

#include <android/log.h>

#include <atomic>
#include <cinttypes>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>

#define LOG_TAG "HelloJniHook"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

using CallVoidMethodVFn = void (*)(JNIEnv*, jobject, jmethodID, va_list);

CallVoidMethodVFn g_original_call_void_method_v = nullptr;
std::atomic<uint64_t> g_hook_calls{0};

// The hook itself: guest code, reached through a table slot. It counts the call
// and chains to the entry it replaced, so behaviour is unchanged for whoever
// legitimately dispatches here.
void HookedCallVoidMethodV(JNIEnv* env, jobject obj, jmethodID method, va_list args) {
  g_hook_calls.fetch_add(1, std::memory_order_relaxed);
  g_original_call_void_method_v(env, obj, method, args);
}

// Make the words holding `slot` writable, write `value`, and put the old
// protection back. A dispatch table usually lives in read-only data, so a hook
// has to open it first; this is what an SDK that hooks JNI does.
bool WriteTableSlot(void** slot, void* value) {
  const uintptr_t page_size = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
  const uintptr_t address = reinterpret_cast<uintptr_t>(slot);
  const uintptr_t first_page = address & ~(page_size - 1);
  const uintptr_t last_page = (address + sizeof(void*) - 1) & ~(page_size - 1);
  const size_t length = static_cast<size_t>(last_page - first_page) + page_size;
  void* page = reinterpret_cast<void*>(first_page);

  if (mprotect(page, length, PROT_READ | PROT_WRITE) != 0) {
    LOGE("mprotect(RW) on the dispatch table failed");
    return false;
  }
  *slot = value;
  if (mprotect(page, length, PROT_READ) != 0) {
    // The write already landed, so the hook is live either way; say so rather
    // than reporting a clean install.
    LOGE("mprotect(R) restoring the dispatch table failed");
    return false;
  }
  return true;
}

bool InstallHook(JNIEnv* env) {
  if (g_original_call_void_method_v != nullptr) {
    return true;
  }
  // const_cast because the table is `const JNINativeInterface*` to its users;
  // an SDK that hooks it writes through exactly this kind of cast.
  auto* functions = const_cast<JNINativeInterface*>(env->functions);
  auto** slot = reinterpret_cast<void**>(&functions->CallVoidMethodV);

  g_original_call_void_method_v = reinterpret_cast<CallVoidMethodVFn>(*slot);
  if (g_original_call_void_method_v == nullptr) {
    LOGE("CallVoidMethodV slot was empty before hooking");
    return false;
  }
  return WriteTableSlot(slot, reinterpret_cast<void*>(&HookedCallVoidMethodV));
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_hellojnihook_MainActivity_probeJniTableHook(JNIEnv* env,
                                                             jobject thiz,
                                                             jobject output_stream) {
  std::string report;
  int failures = 0;

  auto check = [&](const char* name, bool ok, const std::string& detail) {
    report += ok ? "PASS " : "FAIL ";
    report += name;
    if (!detail.empty()) {
      report += " (" + detail + ")";
    }
    report += "\n";
    if (!ok) {
      ++failures;
      LOGE("CHECK FAILED: %s %s", name, detail.c_str());
    } else {
      LOGI("CHECK: %s %s", name, detail.c_str());
    }
  };

  const void* table_before = env->functions;
  check("hook installed", InstallHook(env), "");
  check("table pointer unchanged by hooking",
        env->functions == table_before,
        "a hook replaces an entry, not the table");

  // (1) A guest-originated call through the hooked slot. CallVoidMethod is
  // inline in jni.h and dispatches CallVoidMethodV, so this exercises the slot
  // that was just replaced.
  jclass clazz = env->GetObjectClass(thiz);
  jmethodID note_guest_call = env->GetMethodID(clazz, "noteGuestCall", "(I)V");
  if (note_guest_call == nullptr) {
    env->ExceptionClear();
    check("noteGuestCall resolved", false, "GetMethodID returned null");
  } else {
    const uint64_t before = g_hook_calls.load(std::memory_order_relaxed);
    env->CallVoidMethod(thiz, note_guest_call, 1234);
    const uint64_t after = g_hook_calls.load(std::memory_order_relaxed);
    char detail[64];
    snprintf(detail, sizeof(detail), "hook saw %" PRIu64 " call(s)", after - before);
    check("guest call goes through the hook", after > before, detail);
    check("guest call reached Java", env->ExceptionCheck() == JNI_FALSE, "");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
    }
  }

  // (2) Host-side JNI dispatch through the same slot. Bitmap.compress() hands a
  // Java OutputStream to libhwui, whose SkJavaOutputStream::write pushes every
  // chunk back into Java through functions->CallVoidMethodV from host code.
  jclass bitmap_class = env->FindClass("android/graphics/Bitmap");
  jclass config_class = env->FindClass("android/graphics/Bitmap$Config");
  jclass format_class = env->FindClass("android/graphics/Bitmap$CompressFormat");
  if (bitmap_class == nullptr || config_class == nullptr || format_class == nullptr) {
    env->ExceptionClear();
    check("bitmap classes resolved", false, "FindClass returned null");
  } else {
    jfieldID argb_id = env->GetStaticFieldID(
        config_class, "ARGB_8888", "Landroid/graphics/Bitmap$Config;");
    jfieldID jpeg_id = env->GetStaticFieldID(
        format_class, "JPEG", "Landroid/graphics/Bitmap$CompressFormat;");
    jmethodID create = env->GetStaticMethodID(
        bitmap_class,
        "createBitmap",
        "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;");
    jmethodID compress = env->GetMethodID(
        bitmap_class,
        "compress",
        "(Landroid/graphics/Bitmap$CompressFormat;ILjava/io/OutputStream;)Z");

    jobject argb = env->GetStaticObjectField(config_class, argb_id);
    jobject jpeg = env->GetStaticObjectField(format_class, jpeg_id);
    // Big enough that the encoder writes several chunks, so the host dispatches
    // the hooked slot more than once.
    jobject bitmap = env->CallStaticObjectMethod(bitmap_class, create, 512, 512, argb);
    check("bitmap allocated", bitmap != nullptr && !env->ExceptionCheck(), "512x512 ARGB_8888");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
    }

    if (bitmap != nullptr) {
      const uint64_t before = g_hook_calls.load(std::memory_order_relaxed);
      jboolean ok = env->CallBooleanMethod(bitmap, compress, jpeg, 90, output_stream);
      const bool threw = env->ExceptionCheck() == JNI_TRUE;
      if (threw) {
        env->ExceptionClear();
      }
      const uint64_t after = g_hook_calls.load(std::memory_order_relaxed);

      check("host-dispatched compress survived", ok == JNI_TRUE && !threw, "Bitmap.compress");
      // The guest's hook must not be what host code runs. If the counter moved
      // here, host callers went through guest code and only luck kept the
      // process alive.
      char detail[80];
      snprintf(detail,
               sizeof(detail),
               "hook saw %" PRIu64 " host call(s), want 0",
               after - before);
      check("host dispatch bypassed the guest hook", after == before, detail);
    }
  }

  report += failures == 0 ? "ALL CHECKS PASSED\n" : "SOME CHECKS FAILED\n";
  LOGI("%s", report.c_str());
  return env->NewStringUTF(report.c_str());
}
