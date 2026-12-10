#include <jni.h>
#include <sys/mman.h>
#include <link.h>
#include <unistd.h>
#include <pthread.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdarg>

void WriteLog(const char* fmt, ...) {
    FILE* f = fopen("/sdcard/Download/seedfinder_diag.txt", "a");
    if (!f) f = fopen("/data/local/tmp/seedfinder_diag.txt", "a");
    if (!f) return;
    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    fprintf(f, "\n");
    va_end(args);
    fclose(f);
}

struct Arm64Hook {
    uint8_t* target = nullptr;
    uint8_t origBytes[16]{};

    bool Install(void* targetAddr, void* replacementFn) {
        target = reinterpret_cast<uint8_t*>(targetAddr);
        memcpy(origBytes, target, 16);

        uintptr_t page = reinterpret_cast<uintptr_t>(target) & ~0xFFFULL;
        if (mprotect(reinterpret_cast<void*>(page), 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            WriteLog("ERROR: mprotect failed at %p", targetAddr);
            return false;
        }

        uint32_t* code = reinterpret_cast<uint32_t*>(target);
        code[0] = 0x58000050; // LDR X16, #8
        code[1] = 0xD61F0200; // BR X16
        *reinterpret_cast<uint64_t*>(&code[2]) = reinterpret_cast<uint64_t>(replacementFn);
        __builtin___clear_cache(reinterpret_cast<char*>(target), reinterpret_cast<char*>(target + 16));
        return true;
    }

    void RestoreOrig() {
        if (!target) return;
        uintptr_t page = reinterpret_cast<uintptr_t>(target) & ~0xFFFULL;
        if (mprotect(reinterpret_cast<void*>(page), 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
            memcpy(target, origBytes, 16);
            __builtin___clear_cache(reinterpret_cast<char*>(target), reinterpret_cast<char*>(target + 16));
        }
    }
};

Arm64Hook g_oizHook;
using oiz_raw_t = bool (*)(void* instance, int32_t seed, uint64_t packedSettings, const void* method);

bool hook_oiz_diag(void* instance, int32_t seed, uint64_t packedSettings, const void* method) {
    bool extras = (packedSettings & 0xFF) != 0;
    int32_t difficulty = static_cast<int32_t>(packedSettings >> 32);

    WriteLog("HOOK HIT! instance=%p seed=%d extras=%d difficulty=%d method=%p",
             instance, seed, extras, difficulty, method);

    g_oizHook.RestoreOrig();
    oiz_raw_t real_oiz = reinterpret_cast<oiz_raw_t>(g_oizHook.target);
    bool ok = real_oiz(instance, seed, packedSettings, method);

    void* znr = nullptr;
    if (instance) {
        znr = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(instance) + 0x68);
    }
    WriteLog("real_oiz returned=%d, instance+0x68 (bjm*)=%p", ok, znr);
    return ok;
}

int PhdrCallback(struct dl_phdr_info* info, size_t size, void* data) {
    if (info->dlpi_name && strstr(info->dlpi_name, "libil2cpp.so")) {
        uintptr_t* outBias = reinterpret_cast<uintptr_t*>(data);
        *outBias = static_cast<uintptr_t>(info->dlpi_addr);
        return 1;
    }
    return 0;
}

void* InitThread(void*) {
    WriteLog("InitThread running...");
    uintptr_t loadBias = 0;
    for (int i = 0; i < 100 && loadBias == 0; ++i) {
        dl_iterate_phdr(PhdrCallback, &loadBias);
        if (loadBias == 0) usleep(100000);
    }

    if (loadBias == 0) {
        WriteLog("Timed out waiting for libil2cpp.so");
        return nullptr;
    }

    uintptr_t target = loadBias + 0x2976544;
    uint32_t* insns = reinterpret_cast<uint32_t*>(target);
    WriteLog("libil2cpp loadBias=0x%lx target=0x%lx prologue=[%08x %08x %08x %08x]",
             loadBias, target, insns[0], insns[1], insns[2], insns[3]);

    if (g_oizHook.Install(reinterpret_cast<void*>(target), reinterpret_cast<void*>(hook_oiz_diag))) {
        WriteLog("Diagnostic hook installed on bjt::oiz!");
    }
    return nullptr;
}

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    WriteLog("=== JNI_OnLoad fired! ===");
    pthread_t pt;
    int rc = pthread_create(&pt, nullptr, InitThread, nullptr);
    if (rc != 0) {
        WriteLog("pthread_create failed: %d", rc);
    }
    return JNI_VERSION_1_6;
}
