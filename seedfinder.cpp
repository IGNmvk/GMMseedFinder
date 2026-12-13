#include <jni.h>
#include <sys/mman.h>
#include <sys/uio.h>   // (not strictly needed, harmless)
#include <link.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <cerrno>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cctype>

static const char* LOG_PATH = "/sdcard/Download/seedfinder_diag.txt";
static const char* LOG_PATH2 = "/data/local/tmp/seedfinder_diag.txt";

static std::atomic<bool> g_logLock{false};
static double g_t0 = 0;

static JavaVM* g_vm = nullptr;
static jclass g_unityPlayerClass = nullptr;

static double NowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void WriteLog(const char* fmt, ...) {
    while (g_logLock.exchange(true)) usleep(100);

    FILE* f = fopen(LOG_PATH, "a");
    if (!f) f = fopen(LOG_PATH2, "a");

    if (f) {
        fprintf(f, "[%8.3f] ", NowSec() - g_t0);

        va_list args;
        va_start(args, fmt);
        vfprintf(f, fmt, args);
        va_end(args);

        fputc('\n', f);
        fclose(f);
    }

    g_logLock.store(false);
}

// ------------------------------------------------------------
// Android toast
// ------------------------------------------------------------

static void ShowToast(const char* message) {
    if (!g_vm || !g_unityPlayerClass) {
        WriteLog("TOAST: Java references unavailable");
        return;
    }

    JNIEnv* env = nullptr;
    bool attached = false;

    jint status = g_vm->GetEnv((void**)&env, JNI_VERSION_1_6);

    if (status == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
            WriteLog("TOAST: AttachCurrentThread failed");
            return;
        }
        attached = true;
    } else if (status != JNI_OK) {
        WriteLog("TOAST: GetEnv failed");
        return;
    }

    jobject activity = nullptr;
    jclass toastClass = nullptr;
    jstring text = nullptr;
    jobject toast = nullptr;

    jfieldID activityField = env->GetStaticFieldID(
        g_unityPlayerClass,
        "currentActivity",
        "Landroid/app/Activity;"
    );

    if (activityField)
        activity = env->GetStaticObjectField(
            g_unityPlayerClass, activityField
        );

    if (activity)
        toastClass = env->FindClass("android/widget/Toast");

    if (toastClass) {
        jmethodID makeText = env->GetStaticMethodID(
            toastClass,
            "makeText",
            "(Landroid/content/Context;Ljava/lang/CharSequence;I)Landroid/widget/Toast;"
        );

        if (makeText) {
            text = env->NewStringUTF(message);

            if (text) {
                toast = env->CallStaticObjectMethod(
                    toastClass,
                    makeText,
                    activity,
                    text,
                    1
                );

                if (toast) {
                    jmethodID show = env->GetMethodID(
                        toastClass, "show", "()V"
                    );

                    if (show)
                        env->CallVoidMethod(toast, show);
                }
            }
        }
    }

    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }

    if (toast) env->DeleteLocalRef(toast);
    if (text) env->DeleteLocalRef(text);
    if (toastClass) env->DeleteLocalRef(toastClass);
    if (activity) env->DeleteLocalRef(activity);

    if (attached)
        g_vm->DetachCurrentThread();
}

// ------------------------------------------------------------
// Wake lock (keeps the screen on + CPU awake while scanning)
// ------------------------------------------------------------

static jobject g_wakeLock = nullptr;

// 6 = SCREEN_DIM_WAKE_LOCK (screen stays on, dimmed: cooler, less battery)
// 10 = SCREEN_BRIGHT_WAKE_LOCK (screen stays on at full brightness)
// 1 = PARTIAL_WAKE_LOCK (CPU only, screen may turn off)
static const jint WAKELOCK_LEVEL = 6;

static bool GetEnvAttached(JNIEnv** env, bool* attached) {
    *attached = false;

    jint status = g_vm->GetEnv((void**)env, JNI_VERSION_1_6);

    if (status == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(env, nullptr) != JNI_OK)
            return false;

        *attached = true;
        return true;
    }

    return status == JNI_OK;
}

static void AcquireWakeLock(long timeoutMs) {
    if (!g_vm || !g_unityPlayerClass) {
        WriteLog("WAKELOCK: Java references unavailable");
        return;
    }

    JNIEnv* env = nullptr;
    bool attached = false;

    if (!GetEnvAttached(&env, &attached)) {
        WriteLog("WAKELOCK: could not get JNIEnv");
        return;
    }

    jobject activity = nullptr;
    jstring svcName = nullptr;
    jobject pm = nullptr;
    jstring tag = nullptr;
    jobject wl = nullptr;
    jclass actClass = nullptr;
    jclass pmClass = nullptr;
    jclass wlClass = nullptr;
    bool ok = false;

    jfieldID activityField = env->GetStaticFieldID(
        g_unityPlayerClass,
        "currentActivity",
        "Landroid/app/Activity;"
    );

    if (activityField)
        activity = env->GetStaticObjectField(
            g_unityPlayerClass, activityField
        );

    if (activity) {
        actClass = env->GetObjectClass(activity);

        jmethodID getSvc = env->GetMethodID(
            actClass,
            "getSystemService",
            "(Ljava/lang/String;)Ljava/lang/Object;"
        );

        if (getSvc) {
            svcName = env->NewStringUTF("power");
            pm = env->CallObjectMethod(activity, getSvc, svcName);
        }
    }

    if (pm) {
        pmClass = env->FindClass("android/os/PowerManager");

        jmethodID newWl = pmClass
            ? env->GetMethodID(
                pmClass,
                "newWakeLock",
                "(ILjava/lang/String;)Landroid/os/PowerManager$WakeLock;"
              )
            : nullptr;

        if (newWl) {
            tag = env->NewStringUTF("seedfinder:scan");
            wl = env->CallObjectMethod(pm, newWl, WAKELOCK_LEVEL, tag);
        }
    }

    if (wl && !env->ExceptionCheck()) {
        wlClass = env->GetObjectClass(wl);

        jmethodID setRef = env->GetMethodID(
            wlClass, "setReferenceCounted", "(Z)V"
        );

        jmethodID acquire = env->GetMethodID(
            wlClass, "acquire", "(J)V"
        );

        if (setRef && acquire) {
            env->CallVoidMethod(wl, setRef, JNI_FALSE);
            env->CallVoidMethod(wl, acquire, (jlong)timeoutMs);

            if (!env->ExceptionCheck()) {
                if (g_wakeLock) env->DeleteGlobalRef(g_wakeLock);

                g_wakeLock = env->NewGlobalRef(wl);
                ok = true;
            }
        }
    }

    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        ok = false;
    }

    WriteLog(
        ok ? "WAKELOCK: acquired (level=%d, timeout=%ldms)"
           : "WAKELOCK: FAILED to acquire (permission missing?)",
        (int)WAKELOCK_LEVEL,
        timeoutMs
    );

    if (wlClass) env->DeleteLocalRef(wlClass);
    if (wl) env->DeleteLocalRef(wl);
    if (tag) env->DeleteLocalRef(tag);
    if (pmClass) env->DeleteLocalRef(pmClass);
    if (pm) env->DeleteLocalRef(pm);
    if (svcName) env->DeleteLocalRef(svcName);
    if (actClass) env->DeleteLocalRef(actClass);
    if (activity) env->DeleteLocalRef(activity);

    if (attached)
        g_vm->DetachCurrentThread();
}

static void ReleaseWakeLock() {
    if (!g_vm || !g_wakeLock)
        return;

    JNIEnv* env = nullptr;
    bool attached = false;

    if (!GetEnvAttached(&env, &attached)) {
        WriteLog("WAKELOCK: release could not get JNIEnv");
        return;
    }

    jclass wlClass = env->GetObjectClass(g_wakeLock);

    jmethodID release = wlClass
        ? env->GetMethodID(wlClass, "release", "()V")
        : nullptr;

    if (release)
        env->CallVoidMethod(g_wakeLock, release);

    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }

    if (wlClass) env->DeleteLocalRef(wlClass);

    env->DeleteGlobalRef(g_wakeLock);
    g_wakeLock = nullptr;

    WriteLog("WAKELOCK: released");

    if (attached)
        g_vm->DetachCurrentThread();
}

// ------------------------------------------------------------
// IL2CPP string helper
// ------------------------------------------------------------

static void Il2cppStr(const void* s, char* out, size_t cap) {
    if (!s) {
        snprintf(out, cap, "(null)");
        return;
    }

    int32_t len = *reinterpret_cast<const int32_t*>(
        (const uint8_t*)s + 0x10
    );

    const uint16_t* ch = reinterpret_cast<const uint16_t*>(
        (const uint8_t*)s + 0x14
    );

    if (len < 0 || len > 200) {
        snprintf(out, cap, "(badlen %d)", len);
        return;
    }

    size_t n = 0;

    for (int i = 0; i < len && n + 1 < cap; ++i)
        out[n++] = ch[i] < 128 ? (char)ch[i] : '?';

    out[n] = 0;
}

// ------------------------------------------------------------
// Named spot mapping: S01-S85
// ------------------------------------------------------------

static const char* const g_spotNames[86] = {
    "",
    "CarTrunk",
    "SpiderCellarBars",
    "SpiderCellarBox",
    "SaunaBench",
    "SpiderCellarScrewdriverPlate",
    "CarGlovebox",
    "GarageWallShelf",
    "GarageWorkbench",
    "SpiderCellarWallShelf",
    "SpiderCellarBox1",
    "SpiderCellarIronBarBox2",
    "SpiderCellarRightRoomBox",
    "Well",
    "SpiderCellarGarageExit",
    "CrankPlaceFloor",
    "TargetRoomSpot1",
    "ChestPuzzle",
    "SewerCage",
    "Safe",
    "TargetRoomSpot2",
    "StairsScrewdriverPanel",
    "TargetRoomTable1",
    "TargetRoomTable2",
    "BasementWorkbench",
    "DirtRoomTable",
    "SpongeRoomWall",
    "CrowRoomCabinet",
    "CrowRoomFireplace",
    "SpiderCellarDrainBox",
    "PepperSprayBench",
    "GuillotineMelon",
    "Playhouse",
    "KitchenCab2",
    "ShedLeftShelf",
    "MeatRoomTable1",
    "ShedRightShelf1",
    "TVStand",
    "AbandonedStorageBarrel",
    "StudyCabinet",
    "ShedRightShelf2",
    "AbandonedCloset",
    "AbandonedStorageTable",
    "CrowCage",
    "StudyDrawerRightShelf",
    "StudyDrawerLeftShelf",
    "DiningWindowCabinet1",
    "MeatRoomTable2",
    "AbandonedStorage",
    "KitchenCounter",
    "Microwave",
    "Fridge",
    "StudyCabinetUpperShelf",
    "PepperSprayTable",
    "DiningWindowCabinet2",
    "UpKitchenCabR",
    "PepperSprayWall",
    "UpKitchenCabL",
    "SecretRoomShelf1",
    "FridgeUpperSpot",
    "DiningWallShelf",
    "CrossbowRoomDrawer",
    "TeddyAreaShelf1",
    "SecretRoomShelf2",
    "TeddyAreaShelf2",
    "BookshelfRoom",
    "CrossbowDrawerRight",
    "CrossbowDrawerLeft",
    "SecretRoomUpperShelf",
    "Toilet",
    "MainRoomDrawer",
    "Bedroom1DrawerOpenShelf",
    "Bedroom2DrawerLowerShelf",
    "Bedroom1DrawerUpperShelf",
    "Bedroom1DrawerLeftShelf",
    "Bedroom2DrawerRightShelf",
    "Bedroom2DrawerLeftShelf",
    "ScrewdriverShelf",
    "JailRoomBehindChair",
    "AtticCrawlSpace",
    "JailRoom",
    "CribRoomRightDrawer",
    "JailRoomVent",
    "AtticSpiderCabinet",
    "CribDrawerTop",
    "CribRoomLeftShelf"
};

static const char* GetSpotName(const char* id) {
    if (!id ||
        id[0] != 'S' ||
        id[1] < '0' || id[1] > '9' ||
        id[2] < '0' || id[2] > '9' ||
        id[3] != '\0') {
        return id;
    }

    int number = (id[1] - '0') * 10 + (id[2] - '0');

    if (number < 1 || number > 85)
        return id;

    return g_spotNames[number];
}

// ------------------------------------------------------------
// bjm result inspection
// ------------------------------------------------------------

static void DumpBjm(const void* bjm, int maxRows) {
    if (!bjm) {
        WriteLog("  bjm = null");
        return;
    }

    const uint8_t* b = (const uint8_t*)bjm;

    int32_t zmt = *(const int32_t*)(b + 0x10);
    uint8_t zmu = *(b + 0x14);
    int32_t zmv = *(const int32_t*)(b + 0x18);

    const uint8_t* list = *(const uint8_t* const*)(b + 0x20);

    WriteLog(
        "  bjm=%p zmt=%d zmu=%d zmv=%d list=%p",
        bjm, zmt, zmu, zmv, list
    );

    if (!list) return;

    const uint8_t* items = *(const uint8_t* const*)(list + 0x10);
    int32_t size = *(const int32_t*)(list + 0x18);

    WriteLog("  placements: %d (items=%p)", size, items);

    if (!items || size < 0 || size > 5000) return;

    for (int i = 0; i < size && i < maxRows; ++i) {
        const uint8_t* p = items + 0x20 + i * 24;

        char a[96], c[96];

        Il2cppStr(*(void* const*)(p + 0x0), a, sizeof a);

        int32_t copy = *(const int32_t*)(p + 0x8);

        Il2cppStr(*(void* const*)(p + 0x10), c, sizeof c);

        WriteLog(
            "    [%d] item=%s copy=%d spot=%s",
            i, a, copy, c
        );
    }
}

// ------------------------------------------------------------
// Hook engine
// ------------------------------------------------------------

struct Hook {
    const char* name;
    uintptr_t rva;
    bool isStatic;

    uint8_t* target;
    uint8_t orig[16];
    uint8_t patch[16];

    std::atomic<int> hits{0};
    std::atomic<bool> busy{false};
};

static Hook g_hooks[] = {
    {"bjt::oiz",   0x2976544, false},
    {"bjt::hbb",   0x297804C, false},
    {"bjt::nox",   0x2979AC4, false},
    {"bjt::opj",   0x2972C2C, false},
    {"bjq::oof",   0x295CBEC, true},
    {"bjq::nlf",   0x2965788, true},
    {"bjq::lvn",   0x296A168, true},
    {"bjq::dko",   0x296D600, true},
    {"bjq::mor",   0x296E3A8, true},
    {"bjt::Start", 0x29805CC, false}
};

static const int NHOOKS =
    sizeof(g_hooks) / sizeof(g_hooks[0]);

static uintptr_t g_bias = 0;

static std::atomic<void*> g_bjtThis{nullptr};
static std::atomic<void*> g_lastIListC{nullptr};
static std::atomic<void*> g_lastIListD{nullptr};
static std::atomic<void*> g_lastMethodInfo{nullptr};

using fn6 = uint64_t (*)(
    uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t
);

static void ApplyPatch(Hook& h) {
    memcpy(h.target, h.patch, 16);

    __builtin___clear_cache(
        (char*)h.target,
        (char*)h.target + 16
    );
}

static void RestoreOrig(Hook& h) {
    memcpy(h.target, h.orig, 16);

    __builtin___clear_cache(
        (char*)h.target,
        (char*)h.target + 16
    );
}

// ------------------------------------------------------------
// Scanner state
// ------------------------------------------------------------

static std::atomic<bool> g_scanDone{false};
static std::atomic<long> g_scanProg{0};
static std::atomic<long> g_scanTotal{0};
static std::atomic<long> g_scanNext{0};

// ------------------------------------------------------------
// IL2CPP list helpers
// ------------------------------------------------------------

static const uint8_t* const* ListItems(
    const void* o,
    int& n
) {
    n = 0;

    if (!o) return nullptr;

    const uint8_t* b = (const uint8_t*)o;

    const uint8_t* first =
        *(const uint8_t* const*)(b + 0x10);

    if (first) {
        n = *(const int32_t*)(b + 0x18);

        if (n < 0 || n > 5000) {
            n = 0;
            return nullptr;
        }

        return (const uint8_t* const*)(first + 0x20);
    }

    uint64_t len = *(const uint64_t*)(b + 0x18);

    if (len > 5000) return nullptr;

    n = (int)len;

    return (const uint8_t* const*)(b + 0x20);
}

static void JoinStrs(const void* list, std::string& out) {
    int n;

    auto it = ListItems(list, n);

    char t[96];

    out += '[';

    for (int i = 0; i < n; ++i) {
        Il2cppStr(it[i], t, sizeof t);

        if (i) out += ',';

        out += t;
    }

    out += ']';
}

// ------------------------------------------------------------
// Serialize placements
// ------------------------------------------------------------

static int Serialize(
    const void* bjm,
    std::string& out,
    bool skipFixed = false
) {
    out.clear();

    if (!bjm) return -1;

    const uint8_t* list =
        *(const uint8_t* const*)(
            (const uint8_t*)bjm + 0x20
        );

    if (!list) return -1;

    const uint8_t* items =
        *(const uint8_t* const*)(list + 0x10);

    int32_t size =
        *(const int32_t*)(list + 0x18);

    if (!items || size < 0 || size > 5000)
        return -1;

    char a[96], c[96];

    for (int i = 0; i < size; ++i) {
        const uint8_t* p = items + 0x20 + i * 24;

        Il2cppStr(
            *(void* const*)p,
            a,
            sizeof a
        );

        Il2cppStr(
            *(void* const*)(p + 0x10),
            c,
            sizeof c
        );

        if (skipFixed &&
            (
                strncmp(c, "~fixed:", 7) == 0 ||
                (c[0] == 'P' &&
                 c[1] >= '0' &&
                 c[1] <= '9')
            )) {
            continue;
        }

        if (!out.empty())
            out += '|';

        out += a;
        out += '=';

        const char* readable = GetSpotName(c);

        if (readable && strcmp(readable, c) != 0) {
            out += readable;
            out += '[';
            out += c;
            out += ']';
        } else {
            out += c;
        }
    }

    return size;
}

// ------------------------------------------------------------
// Dump item and spot definitions
// ------------------------------------------------------------

// ---- safe memory reads (a bad pointer returns false instead of crashing) ----
static bool SafeRead(const void* p, void* out, size_t n) {
    if (!p || n == 0 || n > 4096) return false;
    int fd[2];
    if (pipe(fd) != 0) return false;
    bool ok = false;
    ssize_t w = write(fd[1], p, n);          // EFAULT if p is unreadable
    if (w == (ssize_t)n)
        ok = read(fd[0], out, n) == (ssize_t)n;
    close(fd[0]);
    close(fd[1]);
    return ok;
}

static bool SafeStr(const void* s, char* out, size_t cap) {
    uint8_t hdr[0x14];
    if (!SafeRead(s, hdr, sizeof hdr)) return false;
    int32_t len = *(int32_t*)(hdr + 0x10);
    if (len <= 0 || len > 120) return false;
    uint16_t ch[128];
    if (!SafeRead((const uint8_t*)s + 0x14, ch, (size_t)len * 2)) return false;
    size_t n = 0;
    for (int i = 0; i < len && n + 1 < cap; ++i) {
        if (ch[i] < 32 || ch[i] > 126) return false;
        out[n++] = (char)ch[i];
    }
    out[n] = 0;
    return true;
}

// layout 0 = .NET-Core style HashSet: Entry[] at +0x18, 16-byte entries, value at +8
// layout 1 = old Mono style HashSet: T[] slots at +0x20, 8-byte elements
static void CollectSet(const void* hs, int layout, std::vector<std::string>& v) {
    size_t off    = layout == 0 ? 0x18 : 0x20;
    size_t stride = layout == 0 ? 16 : 8;
    size_t valOff = layout == 0 ? 8 : 0;

    uint64_t arr = 0;
    if (!SafeRead((const uint8_t*)hs + off, &arr, 8) || !arr) return;

    int64_t len = 0;
    if (!SafeRead((const uint8_t*)arr + 0x18, &len, 8)) return;
    if (len < 0 || len > 512) return;

    for (int64_t i = 0; i < len; ++i) {
        uint64_t vp = 0;
        if (!SafeRead((const uint8_t*)arr + 0x20 + i * stride + valOff, &vp, 8)) break;
        if (!vp) continue;
        char t[128];
        if (SafeStr((const void*)vp, t, sizeof t)) v.push_back(t);
    }
}

static int g_rawLogged = 0;

static void DumpHexLog(const char* label, const void* p, size_t n) {
    uint8_t b[256];
    if (n > sizeof b) n = sizeof b;
    if (!SafeRead(p, b, n)) { WriteLog("RAW %s unreadable", label); return; }
    char line[600]; int k = 0;
    for (size_t i = 0; i < n && k < 580; ++i)
        k += snprintf(line + k, sizeof line - k, "%02x", b[i]);
    WriteLog("RAW %s: %s", label, line);
}

static void JoinSet(const void* hs, std::string& out) {
    out.clear();
    if (!hs) { out = "(null)"; return; }

    std::vector<std::string> a, b;
    CollectSet(hs, 0, a);
    CollectSet(hs, 1, b);

    const std::vector<std::string>& v = !a.empty() ? a : b;

    if (v.empty()) {
        out = "(unparsed)";
        if (g_rawLogged < 3) {
            ++g_rawLogged;
            DumpHexLog("zmo set object", hs, 0x60);
            uint64_t arr = 0;
            if (SafeRead((const uint8_t*)hs + 0x18, &arr, 8) && arr)
                DumpHexLog("zmo entries@0x18", (const void*)arr, 0x80);
            if (SafeRead((const uint8_t*)hs + 0x20, &arr, 8) && arr)
                DumpHexLog("zmo slots@0x20", (const void*)arr, 0x80);
        }
        return;
    }

    out = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += ',';
        out += v[i];
    }
    out += ']';
}

static void DumpDefs(uint64_t c, uint64_t d) {
    FILE* f = fopen(
        "/sdcard/Download/gmm_defs_dump.txt",
        "w"
    );

    if (!f) {
        WriteLog(
            "DEFS: cannot open dump file (errno=%d %s)",
            errno, strerror(errno)
        );
        return;
    }

    int n;
    char t[96], u[96];

    std::string a, b, e, z;

    auto items = ListItems((void*)c, n);

    fprintf(
        f,
        "# ITEMS (bjk) count=%d : id zmg zmh zmi zmj zmk zml\n",
        n
    );

    for (int i = 0; i < n; ++i) {
        const uint8_t* o = items[i];

        if (!o) continue;

        Il2cppStr(
            *(void* const*)(o + 0x10),
            t, sizeof t
        );

        Il2cppStr(
            *(void* const*)(o + 0x30),
            u, sizeof u
        );

        fprintf(
            f,
            "%s zmg=%d zmh=%d zmi=%d zmj=%d zmk=%d zml=%s\n",
            t,
            *(const int32_t*)(o + 0x18),
            o[0x1C],
            *(const int32_t*)(o + 0x20),
            *(const int32_t*)(o + 0x24),
            o[0x28],
            u
        );
    }

    auto spots = ListItems((void*)d, n);

    fprintf(
        f,
        "# SPOTS (bjl) count=%d : id zmn zmo zmp zmq zmr zms\n",
        n
    );

    for (int i = 0; i < n; ++i) {
        const uint8_t* o = spots[i];

        if (!o) continue;

        Il2cppStr(
            *(void* const*)(o + 0x10),
            t, sizeof t
        );

        a.clear();
        JoinStrs(*(void* const*)(o + 0x28), a);

        b.clear();

        {
            int m;

            auto g = ListItems(
                *(void* const*)(o + 0x30),
                m
            );

            b += '[';

            for (int k = 0; k < m; ++k)
                JoinStrs(g[k], b);

            b += ']';
        }

        e.clear();
        JoinStrs(*(void* const*)(o + 0x40), e);

        JoinSet(*(void* const*)(o + 0x20), z);

        fprintf(
            f,
            "%s zmn=%d zmo=%s zmp=%s zmq=%s zmr=%d zms=%s\n",
            t,
            o[0x18],
            z.c_str(),
            a.c_str(),
            b.c_str(),
            o[0x38],
            e.c_str()
        );
    }

    fclose(f);

    WriteLog(
        "DEFS dumped to /sdcard/Download/gmm_defs_dump.txt"
    );
}

// ------------------------------------------------------------
// Code dump: raw bytes of libil2cpp.so straight from memory.
// Hooked functions are patched in RAM, so their original first
// 16 bytes are put back into the copy before saving.
// Output: <outPath> (raw bytes) + <outPath>.info.txt (addresses)
// ------------------------------------------------------------

static void DumpCode(const char* outPath, uintptr_t rva, size_t len) {
    if (!g_bias) {
        WriteLog("CODEDUMP: no load bias yet");
        return;
    }

    std::vector<uint8_t> buf(len);

    memcpy(buf.data(), (const void*)(g_bias + rva), len);

    int restored = 0;

    for (int i = 0; i < NHOOKS; ++i) {
        uintptr_t r = g_hooks[i].rva;

        if (r >= rva && r + 16 <= rva + len) {
            memcpy(buf.data() + (r - rva), g_hooks[i].orig, 16);
            ++restored;
        }
    }

    FILE* f = fopen(outPath, "wb");

    if (!f) {
        WriteLog(
            "CODEDUMP: cannot open %s (errno=%d %s)",
            outPath, errno, strerror(errno)
        );
        return;
    }

    size_t wrote = fwrite(buf.data(), 1, buf.size(), f);

    fclose(f);

    std::string infoPath = std::string(outPath) + ".info.txt";

    if (FILE* inf = fopen(infoPath.c_str(), "w")) {
        fprintf(inf, "file=%s\n", outPath);
        fprintf(inf, "start_rva=0x%lx\n", (unsigned long)rva);
        fprintf(inf, "length=0x%lx\n", (unsigned long)len);
        fprintf(inf, "load_bias=0x%lx\n", (unsigned long)g_bias);
        fprintf(inf, "hook_prologues_restored=%d\n", restored);

        for (int i = 0; i < NHOOKS; ++i) {
            fprintf(
                inf,
                "hook %s rva=0x%lx\n",
                g_hooks[i].name,
                (unsigned long)g_hooks[i].rva
            );
        }

        fclose(inf);
    }

    WriteLog(
        "CODEDUMP: wrote %zu bytes to %s (rva=0x%lx, %d prologues restored)",
        wrote, outPath, (unsigned long)rva, restored
    );
}

// ------------------------------------------------------------
// Spot map
// ------------------------------------------------------------

struct V3 {
    float x, y, z;
};

static std::string ObjName(void* o) {
    typedef void* (*fn_t)(void*, const void*);

    char buf[128];

    void* str = ((fn_t)(
        g_bias + 0x5204090
    ))(o, nullptr);

    Il2cppStr(str, buf, sizeof buf);

    return buf;
}

static std::string PathOfTr(
    void* tr,
    void* (*get_parent)(void*, const void*)
) {
    std::string path = ObjName(tr);

    void* par = get_parent(tr, nullptr);

    for (int d = 0; par && d < 8; ++d) {
        path = ObjName(par) + "/" + path;
        par = get_parent(par, nullptr);
    }

    return path;
}

static void DumpSpotMap() {
    void* bjt = g_bjtThis.load();

    if (!bjt || !g_bias) {
        WriteLog("SPOTMAP: no bjt instance captured");
        return;
    }

    typedef void* (*fn_tr)(void*, const void*);
    typedef V3 (*fn_pos)(void*, const void*);

    fn_tr get_transform =
        (fn_tr)(g_bias + 0x51FAA3C);

    fn_pos get_position =
        (fn_pos)(g_bias + 0x520C7EC);

    fn_tr get_parent =
        (fn_tr)(g_bias + 0x520C714);

    int n;

    auto pts = ListItems(
        *(void* const*)((const uint8_t*)bjt + 0x28),
        n
    );

    typedef void* (*fn_os)(
        V3, float, int, int, const void*
    );

    fn_os overlap =
        (fn_os)(g_bias + 0x527FFEC);

    FILE* f = fopen(
        "/sdcard/Download/gmm_spots_map.txt",
        "w"
    );

    if (!f) {
        WriteLog(
            "SPOTMAP: cannot open output (errno=%d %s)",
            errno, strerror(errno)
        );
        return;
    }

    FILE* nf = fopen(
        "/sdcard/Download/gmm_spots_near.txt",
        "w"
    );

    if (nf) {
        fprintf(
            nf,
            "# closest colliders within 1.2m\n"
        );
    }

    fprintf(
        f,
        "# id | hierarchy path | x,y,z | maxSize startsClosed puzzleReward extrasOnly\n"
    );

    int ok = 0;

    for (int i = 0; i < n; ++i) {
        const uint8_t* o = pts[i];

        if (!o) continue;

        char id[64];

        Il2cppStr(
            *(void* const*)(o + 0x20),
            id,
            sizeof id
        );

        void* tr = get_transform((void*)o, nullptr);

        V3 pos = get_position(tr, nullptr);

        std::string path = ObjName((void*)o);

        void* par = get_parent(tr, nullptr);

        for (int d = 0; par && d < 8; ++d) {
            path = ObjName(par) + "/" + path;
            par = get_parent(par, nullptr);
        }

        fprintf(
            f,
            "%s | %s | %.2f,%.2f,%.2f | %d %d %d %d\n",
            id,
            path.c_str(),
            pos.x, pos.y, pos.z,
            *(const int32_t*)(o + 0x40),
            o[0x6A],
            o[0x68],
            o[0x69]
        );

        ++ok;

        if (nf) {
            fprintf(
                nf,
                "%s @ %.2f,%.2f,%.2f\n",
                id, pos.x, pos.y, pos.z
            );

            void* arr = overlap(
                pos, 1.2f, -1, 0, nullptr
            );

            if (arr) {
                uint64_t len = *(const uint64_t*)(
                    (const uint8_t*)arr + 0x18
                );

                if (len > 200) len = 200;

                std::vector<std::pair<float, std::string>> es;

                for (uint64_t k = 0; k < len; ++k) {
                    void* col = *(void* const*)(
                        (const uint8_t*)arr + 0x20 + k * 8
                    );

                    if (!col) continue;

                    void* ctr = get_transform(col, nullptr);

                    V3 cp = get_position(ctr, nullptr);

                    float dd = sqrtf(
                        (cp.x - pos.x) * (cp.x - pos.x) +
                        (cp.y - pos.y) * (cp.y - pos.y) +
                        (cp.z - pos.z) * (cp.z - pos.z)
                    );

                    es.push_back({
                        dd,
                        ObjName(col) + " | " +
                        PathOfTr(ctr, get_parent)
                    });
                }

                std::sort(
                    es.begin(),
                    es.end(),
                    [](const auto& a, const auto& b) {
                        return a.first < b.first;
                    }
                );

                for (size_t k = 0; k < es.size() && k < 10; ++k) {
                    fprintf(
                        nf,
                        "   %.2f | %s\n",
                        es[k].first,
                        es[k].second.c_str()
                    );
                }
            }
        }
    }

    fclose(f);

    if (nf) fclose(nf);

    WriteLog(
        "SPOTMAP: wrote %d of %d spawn points",
        ok, n
    );
}

// ------------------------------------------------------------
// Config file: gmm_scan.txt
// Searched in this order; the first one that opens is used.
// ------------------------------------------------------------

struct ScanConfig {
    long start = 0;       // first seed to scan
    long count = 50000;   // how many seeds to scan
    long chunk = 50000;   // seeds per output file
    long budget = 0;      // stop after N seconds (0 = no limit)
    long resume = 0;      // 1 = continue from gmm_scan_progress.txt
    long wakelock = 1;    // 1 = keep screen on while scanning
    long toastStep = 15;  // progress toast every N percent (0 = off)
    long skipFixed = 1;   // 1 = leave painting pieces / ~fixed spots out of the output
    long dumpCode = 1;    // 1 = save raw code bytes + defs before scanning
};

static const char* const CFG_PATHS[] = {
    "/sdcard/Download/gmm_scan.txt",
    "/data/local/tmp/gmm_scan.txt",
    "/sdcard/gmm_scan.txt"
};

static const int NCFG_PATHS =
    sizeof(CFG_PATHS) / sizeof(CFG_PATHS[0]);

static void WriteDefaultCfg() {
    FILE* f = nullptr;

    for (int i = 0; i < NCFG_PATHS && !f; ++i) {
        f = fopen(CFG_PATHS[i], "w");

        if (f) {
            WriteLog("CFG: created template at %s", CFG_PATHS[i]);
        } else {
            WriteLog(
                "CFG: could not create %s (errno=%d %s)",
                CFG_PATHS[i], errno, strerror(errno)
            );
        }
    }

    if (!f) return;

    fputs(
        "# GMM seed scanner settings\n"
        "# Edit the numbers, save the file, then start the game.\n"
        "# Lines starting with # are ignored.\n"
        "\n"
        "# First seed to scan.\n"
        "start=0\n"
        "\n"
        "# How many seeds to scan (end seed = start + count).\n"
        "# Use 0 to only dump the code/defs and not scan anything.\n"
        "count=50000\n"
        "\n"
        "# Seeds per output file (gmm_e1_d1_seeds_00.txt, _01, ...).\n"
        "chunk=50000\n"
        "\n"
        "# 1 = continue from where the last scan stopped\n"
        "# (reads gmm_scan_progress.txt, still ends at start + count).\n"
        "resume=0\n"
        "\n"
        "# Stop after this many seconds (0 = no limit).\n"
        "budget=0\n"
        "\n"
        "# 1 = keep the screen on while scanning, 0 = off.\n"
        "wakelock=1\n"
        "\n"
        "# Show a progress toast every N percent of a file (0 = no toasts).\n"
        "toast_step=15\n"
        "\n"
        "# 1 = leave painting pieces (P01-P12) and ~fixed entries out of the output.\n"
        "skip_fixed=1\n"
        "\n"
        "# 1 = save raw code bytes (gmm_code_2950000.bin) and the defs dump\n"
        "# before scanning, for porting the generator to a PC.\n"
        "dump_code=1\n"
        "\n"
        "# To stop a running scan early, create an empty file named\n"
        "# gmm_scan.stop in the same folder.\n",
        f
    );

    fclose(f);
}

static std::string TrimStr(const std::string& in) {
    size_t a = 0, b = in.size();

    while (a < b && isspace((unsigned char)in[a])) ++a;
    while (b > a && isspace((unsigned char)in[b - 1])) --b;

    return in.substr(a, b - a);
}

static ScanConfig LoadConfig() {
    ScanConfig cfg;

    FILE* f = nullptr;
    const char* used = nullptr;

    for (int i = 0; i < NCFG_PATHS; ++i) {
        f = fopen(CFG_PATHS[i], "r");

        if (f) {
            used = CFG_PATHS[i];
            break;
        }

        WriteLog(
            "CFG: cannot open %s (errno=%d %s)",
            CFG_PATHS[i], errno, strerror(errno)
        );
    }

    if (!f) {
        WriteLog("CFG: no config found, creating a template with defaults");

        WriteDefaultCfg();
        return cfg;
    }

    WriteLog("CFG: reading %s", used);

    std::string text;
    char buf[512];
    size_t got;

    while ((got = fread(buf, 1, sizeof buf, f)) > 0)
        text.append(buf, got);

    fclose(f);

    // Strip a UTF-8 BOM if the editor added one.
    if (text.size() >= 3 &&
        (uint8_t)text[0] == 0xEF &&
        (uint8_t)text[1] == 0xBB &&
        (uint8_t)text[2] == 0xBF) {
        text.erase(0, 3);
    }

    if (text.find('=') == std::string::npos) {
        // Old format: "start count budget". A negative start meant resume.
        long a = 0, b = 0, c = 0;

        int n = sscanf(text.c_str(), "%ld %ld %ld", &a, &b, &c);

        if (n >= 2) {
            cfg.start = a;
            cfg.count = b;

            if (n >= 3) cfg.budget = c;

            if (cfg.start < 0) {
                cfg.start = 0;
                cfg.resume = 1;
            }

            WriteLog("CFG: old format, parsed %d values", n);
        } else {
            WriteLog("CFG: could not read %s, using defaults", used);
        }
    } else {
        size_t pos = 0;

        while (pos < text.size()) {
            size_t eol = text.find('\n', pos);

            if (eol == std::string::npos) eol = text.size();

            std::string line = text.substr(pos, eol - pos);

            pos = eol + 1;

            size_t hash = line.find('#');

            if (hash != std::string::npos) line.erase(hash);

            size_t eq = line.find('=');

            if (eq == std::string::npos) continue;

            std::string key = TrimStr(line.substr(0, eq));
            std::string val = TrimStr(line.substr(eq + 1));

            for (char& ch : key) ch = (char)tolower((unsigned char)ch);

            char* endp = nullptr;
            long v = strtol(val.c_str(), &endp, 10);

            if (val.empty() || endp == val.c_str()) {
                WriteLog(
                    "CFG: bad value for '%s': '%s' (ignored)",
                    key.c_str(), val.c_str()
                );
                continue;
            }

            if (key == "start") cfg.start = v;
            else if (key == "count") cfg.count = v;
            else if (key == "chunk") cfg.chunk = v;
            else if (key == "budget") cfg.budget = v;
            else if (key == "resume") cfg.resume = v;
            else if (key == "wakelock") cfg.wakelock = v;
            else if (key == "toast_step") cfg.toastStep = v;
            else if (key == "skip_fixed") cfg.skipFixed = v;
            else if (key == "dump_code") cfg.dumpCode = v;
            else
                WriteLog("CFG: unknown key '%s' (ignored)", key.c_str());
        }
    }

    // Sanity limits.
    if (cfg.start < 0) cfg.start = 0;
    if (cfg.count < 0) cfg.count = 0;
    if (cfg.chunk < 1) cfg.chunk = 50000;
    if (cfg.budget < 0) cfg.budget = 0;
    if (cfg.toastStep < 0) cfg.toastStep = 0;
    if (cfg.toastStep > 100) cfg.toastStep = 100;

    WriteLog(
        "CFG: start=%ld count=%ld chunk=%ld budget=%ld resume=%ld wakelock=%ld toast_step=%ld skip_fixed=%ld dump_code=%ld",
        cfg.start, cfg.count, cfg.chunk, cfg.budget,
        cfg.resume, cfg.wakelock, cfg.toastStep,
        cfg.skipFixed, cfg.dumpCode
    );

    return cfg;
}

// ------------------------------------------------------------
// Scan runner
// ------------------------------------------------------------

static void RunScan(
    Hook& h,
    uint64_t settings,
    uint64_t c,
    uint64_t d,
    uint64_t e,
    uint64_t method,
    uint64_t gameResult
) {
    fn6 fn = (fn6)h.target;

    ScanConfig cfg = LoadConfig();

    long start = cfg.start;
    long count = cfg.count;
    long budget = cfg.budget;
    long endSeed = start + count;

    if (cfg.resume) {
        long saved = start;

        if (FILE* f = fopen(
            "/sdcard/Download/gmm_scan_progress.txt", "r"
        )) {
            if (fscanf(f, "%ld", &saved) != 1)
                saved = start;

            fclose(f);
        }

        if (saved < start) saved = start;
        if (saved > endSeed) saved = endSeed;

        WriteLog("CFG: resume=1, continuing from seed %ld", saved);

        start = saved;
    }

    if (endSeed < start)
        endSeed = start;

    long totalRemaining = endSeed - start;

    g_scanTotal = endSeed;
    g_scanProg = start;
    g_scanNext = start;

    remove("/sdcard/Download/gmm_scan.stop");

    WriteLog(
        "SCAN begin start=%ld end=%ld remaining=%ld budget=%lds settings=0x%llx",
        start,
        endSeed,
        totalRemaining,
        budget,
        (unsigned long long)settings
    );

    DumpDefs(c, d);
    DumpSpotMap();

    if (cfg.dumpCode) {
        DumpCode(
            "/sdcard/Download/gmm_code_2950000.bin",
            0x2950000,
            0x32000
        );

        ShowToast("Code dump saved to Download folder.");
    }

    // Self-check against the game's current result.
    int32_t gameSeed = gameResult
        ? *(const int32_t*)((const uint8_t*)gameResult + 0x10)
        : 0;

    std::string ref, again1, again2;

    Serialize((void*)gameResult, ref);

    uint64_t r1 = fn(
        (uint64_t)(uint32_t)gameSeed,
        settings, c, d, e, method
    );

    uint64_t r2 = fn(
        (uint64_t)(uint32_t)gameSeed,
        settings, c, d, e, method
    );

    Serialize((void*)r1, again1);
    Serialize((void*)r2, again2);

    WriteLog(
        "SELFCHECK seed=%d same_as_game=%d deterministic=%d len=%zu",
        gameSeed,
        (int)(ref == again1),
        (int)(again1 == again2),
        ref.size()
    );

    if (ref != again1) {
        WriteLog(
            "SCAN aborted: re-running the game's seed does not reproduce its result"
        );

        ShowToast("Seed scan aborted: self-check failed.");
        return;
    }

    if (count == 0) {
        WriteLog("SCAN skipped: count=0 (dump only)");
        ShowToast("Dump finished (count=0, no scan).");
        return;
    }

    const long CHUNK = cfg.chunk;

    // Keep the screen on and the CPU awake for the whole scan
    // (auto-releases after 6 hours as a safety net).
    if (cfg.wakelock)
        AcquireWakeLock(6L * 60L * 60L * 1000L);

    // Progress toast: "part X/Y - N%", refreshed every toast_step percent.
    const long totalParts = (endSeed + CHUNK - 1) / CHUNK;
    int lastStep = -1;

    FILE* out = nullptr;
    long curChunk = -1;

    double t0 = NowSec();

    long done = 0;
    long fail = 0;
    long next = start;

    bool stopped = false;
    bool timeExpired = false;
    bool openFailed = false;

    std::string s;

    for (long seed = start; seed < endSeed; ++seed) {
        long chunk = seed / CHUNK;

        if (chunk != curChunk) {
            if (out) fclose(out);

            char path[128];

            snprintf(
                path,
                sizeof path,
                "/sdcard/Download/gmm_e%d_d%d_seeds_%02ld.txt",
                (int)(settings & 0xFF),
                (int)(settings >> 32),
                chunk
            );

            out = fopen(
                path,
                (seed % CHUNK == 0) ? "w" : "a"
            );

            curChunk = chunk;
            lastStep = -1;

            if (!out) {
                WriteLog(
                    "SCAN aborted: cannot open %s (errno=%d %s)",
                    path, errno, strerror(errno)
                );

                openFailed = true;
                break;
            }
        }

        // Progress toast every toast_step percent of the current part.
        int pct = (int)(((seed % CHUNK) * 100) / CHUNK);
        int step = cfg.toastStep > 0 ? pct / (int)cfg.toastStep : -2;

        if (cfg.toastStep > 0 && step != lastStep) {
            lastStep = step;

            char msg[96];

            snprintf(
                msg,
                sizeof msg,
                "part %ld/%ld - %d%%",
                chunk + 1,
                totalParts,
                pct
            );

            ShowToast(msg);
        }

        uint64_t r = fn(
            (uint64_t)(uint32_t)seed,
            settings, c, d, e, method
        );

        int n = Serialize(
            (void*)r,
            s,
            cfg.skipFixed != 0
        );

        if (n < 0) {
            ++fail;
        } else {
            fprintf(
                out,
                "%ld;%s\n",
                seed,
                s.c_str()
            );
        }

        ++done;

        next = seed + 1;

        g_scanProg = next;
        g_scanNext = next;

        if ((done % 2000) == 0) {
            if (out) fflush(out);

            if (FILE* pf = fopen(
                "/sdcard/Download/gmm_scan_progress.txt",
                "w"
            )) {
                fprintf(pf, "%ld\n", next);
                fclose(pf);
            }
        }

        if ((done & 63) == 0) {
            if (budget > 0 && NowSec() - t0 > budget) {
                timeExpired = true;
                break;
            }

            if (access(
                "/sdcard/Download/gmm_scan.stop",
                F_OK
            ) == 0) {
                stopped = true;
                break;
            }
        }
    }

    if (out) {
        fflush(out);
        fclose(out);
    }

    ReleaseWakeLock();

    double dt = NowSec() - t0;

    if (FILE* f = fopen(
        "/sdcard/Download/gmm_scan_progress.txt",
        "w"
    )) {
        fprintf(f, "%ld\n", next);
        fclose(f);
    }

    double ms = done
        ? dt * 1000.0 / done
        : 0.0;

    WriteLog(
        "SCAN end: %ld seeds in %.2fs (%.3f ms/seed), failed=%ld, stopped=%d, next=%ld",
        done, dt, ms, fail, (int)stopped, next
    );

    if (ms > 0) {
        WriteLog(
            "ESTIMATE: 1,000,000 seeds ~ %.1f minutes at this speed",
            ms * 1e6 / 1000.0 / 60.0
        );
    }

    char notification[192];

    if (next >= endSeed &&
        !stopped &&
        !timeExpired &&
        !openFailed) {

        snprintf(
            notification,
            sizeof notification,
            "Seed scan complete! %ld seeds processed.",
            done
        );
    } else {
        snprintf(
            notification,
            sizeof notification,
            "Seed scan paused: %ld/%ld processed. Check progress.",
            next - start,
            totalRemaining
        );
    }

    WriteLog("%s", notification);
    ShowToast(notification);
}

// ------------------------------------------------------------
// Hook dispatch
// ------------------------------------------------------------

static uint64_t Dispatch(
    int i,
    uint64_t a0,
    uint64_t a1,
    uint64_t a2,
    uint64_t a3,
    uint64_t a4,
    uint64_t a5
) {
    Hook& h = g_hooks[i];

    int n = ++h.hits;

    if (strcmp(h.name, "bjt::opj") == 0)
        g_bjtThis = (void*)a0;

    if (h.busy.exchange(true)) {
        RestoreOrig(h);

        uint64_t r = ((fn6)h.target)(
            a0, a1, a2, a3, a4, a5
        );

        ApplyPatch(h);

        return r;
    }

    bool log = n <= 20;

    if (log) {
        if (h.isStatic) {
            WriteLog(
                "HIT %s #%d seed=%d settings=0x%llx extras=%d diff=%d c=%p d=%p e=%d method=%p",
                h.name,
                n,
                (int32_t)a0,
                (unsigned long long)a1,
                (int)(a1 & 0xFF),
                (int32_t)(a1 >> 32),
                (void*)a2,
                (void*)a3,
                (int32_t)a4,
                (void*)a5
            );
        } else {
            WriteLog(
                "HIT %s #%d this=%p seed=%d settings=0x%llx extras=%d diff=%d method=%p",
                h.name,
                n,
                (void*)a0,
                (int32_t)a1,
                (unsigned long long)a2,
                (int)(a2 & 0xFF),
                (int32_t)(a2 >> 32),
                (void*)a3
            );
        }
    }

    if (h.isStatic) {
        g_lastIListC = (void*)a2;
        g_lastIListD = (void*)a3;
        g_lastMethodInfo = (void*)a5;
    }

    RestoreOrig(h);

    uint64_t r = ((fn6)h.target)(
        a0, a1, a2, a3, a4, a5
    );

    if (h.isStatic &&
        strcmp(h.name, "bjq::oof") == 0 &&
        !g_scanDone.exchange(true)) {

        RunScan(
            h,
            a1,
            a2,
            a3,
            a4,
            a5,
            r
        );
    }

    ApplyPatch(h);

    if (log) {
        if (h.isStatic) {
            if (n <= 2)
                DumpBjm((void*)r, 60);
            else
                WriteLog(
                    "  %s returned bjm=%p",
                    h.name, (void*)r
                );
        } else {
            WriteLog(
                "  %s returned=%d",
                h.name,
                (int)(r & 0xFF)
            );

            if (a0 &&
                strcmp(h.name, "bjt::Start") != 0) {

                const void* bjm = *(void* const*)(
                    (const uint8_t*)a0 + 0x68
                );

                if (n <= 2)
                    DumpBjm(bjm, 60);
            }
        }
    }

    h.busy.store(false);

    return r;
}

template <int I>
static uint64_t Thunk(
    uint64_t a0,
    uint64_t a1,
    uint64_t a2,
    uint64_t a3,
    uint64_t a4,
    uint64_t a5
) {
    return Dispatch(
        I, a0, a1, a2, a3, a4, a5
    );
}

static void* g_thunks[] = {
    (void*)Thunk<0>,
    (void*)Thunk<1>,
    (void*)Thunk<2>,
    (void*)Thunk<3>,
    (void*)Thunk<4>,
    (void*)Thunk<5>,
    (void*)Thunk<6>,
    (void*)Thunk<7>,
    (void*)Thunk<8>,
    (void*)Thunk<9>
};

// ------------------------------------------------------------
// Hook installation
// ------------------------------------------------------------

static bool InstallHook(
    Hook& h,
    void* thunk,
    uintptr_t bias
) {
    h.target = reinterpret_cast<uint8_t*>(
        bias + h.rva
    );

    memcpy(h.orig, h.target, 16);

    uintptr_t start =
        reinterpret_cast<uintptr_t>(h.target) & ~0xFFFULL;

    uintptr_t end =
        (reinterpret_cast<uintptr_t>(h.target) + 16 + 0xFFF)
        & ~0xFFFULL;

    if (mprotect(
        reinterpret_cast<void*>(start),
        end - start,
        PROT_READ | PROT_WRITE | PROT_EXEC
    ) != 0) {
        WriteLog(
            "ERROR mprotect failed for %s at %p",
            h.name, h.target
        );

        return false;
    }

    uint32_t* code =
        reinterpret_cast<uint32_t*>(h.patch);

    code[0] = 0x58000050;
    code[1] = 0xD61F0200;

    *reinterpret_cast<uint64_t*>(&code[2]) =
        reinterpret_cast<uint64_t>(thunk);

    ApplyPatch(h);

    bool ok = memcmp(
        h.target,
        h.patch,
        16
    ) == 0;

    uint32_t* o =
        reinterpret_cast<uint32_t*>(h.orig);

    WriteLog(
        "%s @%p orig=[%08x %08x %08x %08x] patch_verified=%d",
        h.name,
        h.target,
        o[0], o[1], o[2], o[3],
        (int)ok
    );

    return ok;
}

// ------------------------------------------------------------
// libil2cpp load bias
// ------------------------------------------------------------

static int PhdrCallback(
    struct dl_phdr_info* info,
    size_t,
    void* data
) {
    if (info->dlpi_name &&
        strstr(info->dlpi_name, "libil2cpp.so")) {

        *reinterpret_cast<uintptr_t*>(data) =
            static_cast<uintptr_t>(info->dlpi_addr);

        return 1;
    }

    return 0;
}

// ------------------------------------------------------------
// Heartbeat
// ------------------------------------------------------------

static void* Heartbeat(void*) {
    for (;;) {
        sleep(5);

        char buf[640];
        int n = 0;

        n += snprintf(
            buf + n,
            sizeof(buf) - n,
            "alive:"
        );

        for (int k = 0; k < NHOOKS; ++k) {
            n += snprintf(
                buf + n,
                sizeof(buf) - n,
                " %s=%d",
                g_hooks[k].name,
                g_hooks[k].hits.load()
            );
        }

        n += snprintf(
            buf + n,
            sizeof(buf) - n,
            " scan=%ld/%ld done=%d next=%ld",
            g_scanProg.load(),
            g_scanTotal.load(),
            (int)g_scanDone.load(),
            g_scanNext.load()
        );

        WriteLog("%s", buf);
    }

    return nullptr;
}

// ------------------------------------------------------------
// Initialization thread
// ------------------------------------------------------------

static void* InitThread(void*) {
    WriteLog(
        "InitThread running (pid=%d)",
        getpid()
    );

    uintptr_t bias = 0;

    for (int i = 0; i < 300 && bias == 0; ++i) {
        dl_iterate_phdr(
            PhdrCallback,
            &bias
        );

        if (!bias)
            usleep(100000);
    }

    if (!bias) {
        WriteLog(
            "Timed out waiting for libil2cpp.so"
        );

        return nullptr;
    }

    g_bias = bias;

    WriteLog(
        "libil2cpp loadBias=0x%lx",
        (unsigned long)bias
    );

    int okCount = 0;

    for (int i = 0; i < NHOOKS; ++i) {
        if (InstallHook(
            g_hooks[i],
            g_thunks[i],
            bias
        )) {
            ++okCount;
        }
    }

    WriteLog(
        "hooks installed: %d / %d",
        okCount,
        NHOOKS
    );

    pthread_t hb;

    pthread_create(
        &hb,
        nullptr,
        Heartbeat,
        nullptr
    );

    return nullptr;
}

// ------------------------------------------------------------
// JNI entry
// ------------------------------------------------------------

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(
    JavaVM* vm,
    void*
) {
    g_vm = vm;
    g_t0 = NowSec();

    JNIEnv* env = nullptr;

    if (vm->GetEnv(
        (void**)&env,
        JNI_VERSION_1_6
    ) == JNI_OK) {

        jclass local = env->FindClass(
            "com/unity3d/player/UnityPlayer"
        );

        if (local) {
            g_unityPlayerClass =
                (jclass)env->NewGlobalRef(local);

            env->DeleteLocalRef(local);
        }

        if (env->ExceptionCheck())
            env->ExceptionClear();
    }

    FILE* f = fopen(LOG_PATH, "w");

    if (f) fclose(f);

    WriteLog(
        "=== JNI_OnLoad fired (v9: gmm_scan.txt config + code dump + skip_fixed + zmo dump) ==="
    );

    pthread_t pt;

    int rc = pthread_create(
        &pt,
        nullptr,
        InitThread,
        nullptr
    );

    if (rc != 0)
        WriteLog(
            "pthread_create failed: %d",
            rc
        );

    return JNI_VERSION_1_6;
}
