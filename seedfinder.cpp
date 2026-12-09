#include <jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <unistd.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include "dobby.h"

#define LOG_TAG "GMM_SeedFinder"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

constexpr int START_SEED = 0;
constexpr int END_SEED   = 1000000; // 1 million seeds (~1-3 seconds)
constexpr int MIN_SCORE_TO_SAVE = 4;

struct Il2CppString {
    void* klass;
    void* monitor;
    int32_t length;
    char16_t chars[1];
};

template <typename T>
struct Il2CppArray {
    void* klass;
    void* monitor;
    void* bounds;
    uintptr_t max_length;
    T vector[1];
};

template <typename T>
struct Il2CppList {
    void* klass;
    void* monitor;
    Il2CppArray<T>* items; // +0x10
    int32_t size;          // +0x18
    int32_t version;       // +0x1C
};

// Placement (TypeDefIndex: 2038) -> 24 bytes
struct Placement {
    Il2CppString* ItemId; // +0x00
    int32_t Copy;         // +0x08
    int32_t _pad;         // +0x0C
    Il2CppString* SpotId; // +0x10
};

// bjm (TypeDefIndex: 2039)
struct bjm {
    void* klass;                // +0x00
    void* monitor;              // +0x08
    int32_t zmt;                // +0x10
    bool zmu;                   // +0x14
    int32_t zmv;                // +0x18
    int32_t _pad;               // +0x1C
    Il2CppList<Placement>* zmw; // +0x20
    Il2CppString* zmx;          // +0x28
};

// GenerationSettings (TypeDefIndex: 2035) -> 8 bytes, passed in X2 on ARM64
struct GenerationSettings {
    bool Extras;        // +0x00
    int32_t Difficulty; // +0x04
};

std::string GetPackageName() {
    FILE* f = fopen("/proc/self/cmdline", "r");
    if (!f) return "com.DefaultCompany.GrannyMultiplayer";
    char buf[256] = {0};
    fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    return std::string(buf);
}

std::string ToUtf8(Il2CppString* str) {
    if (!str || str->length <= 0 || str->length > 512) return "";
    std::string out;
    out.reserve(str->length);
    for (int i = 0; i < str->length; ++i) {
        char16_t c = str->chars[i];
        out.push_back(c < 128 ? static_cast<char>(c) : '?');
    }
    return out;
}

bool IsDoorItem(const std::string& id) {
    return id.find("Battery") != std::string::npos ||
           id.find("HouseKey") != std::string::npos ||
           id.find("Master") != std::string::npos ||
           id.find("HangLock") != std::string::npos ||
           id.find("Padlock") != std::string::npos ||
           id.find("Hammer") != std::string::npos ||
           id.find("CodePlatta") != std::string::npos ||
           id.find("Code") != std::string::npos;
}

bool IsSewerItem(const std::string& id) {
    return id.find("ChainCutter") != std::string::npos ||
           id.find("WoodenStick") != std::string::npos ||
           id.find("Stick") != std::string::npos ||
           id.find("Rusty") != std::string::npos ||
           id.find("Book") != std::string::npos;
}

bool IsCarItem(const std::string& id) {
    return id.find("CarKey") != std::string::npos ||
           id.find("Gas") != std::string::npos ||
           id.find("Fuel") != std::string::npos ||
           id.find("HangLock") != std::string::npos ||
           id.find("Spark") != std::string::npos ||
           id.find("Engine") != std::string::npos ||
           id.find("CarBattery") != std::string::npos ||
           id.find("Wrench") != std::string::npos;
}

std::string GetZoneBucket(const std::string& spot) {
    if (spot.find("Basement") != std::string::npos || spot.find("Cellar") != std::string::npos || spot.find("Garage") != std::string::npos)
        return "BASEMENT_GARAGE";
    if (spot.find("Sewer") != std::string::npos || spot.find("Tunnel") != std::string::npos)
        return "SEWER";
    if (spot.find("Bedroom") != std::string::npos || spot.find("Bath") != std::string::npos || spot.find("Upstairs") != std::string::npos)
        return "UPSTAIRS";
    if (spot.find("Kitchen") != std::string::npos || spot.find("Dining") != std::string::npos || spot.find("Living") != std::string::npos || spot.find("Main") != std::string::npos)
        return "MAIN_FLOOR";
    if (spot.find("Attic") != std::string::npos || spot.find("Roof") != std::string::npos)
        return "ATTIC";
    if (spot.find("Yard") != std::string::npos || spot.find("Shed") != std::string::npos || spot.find("Well") != std::string::npos)
        return "BACKYARD";
    return "OTHER_" + spot.substr(0, std::min<size_t>(6, spot.size()));
}

// Exact ARM64 IL2CPP signature: X0=instance, X1=seed, X2=settings, X3=MethodInfo*
using oiz_t = bool (*)(void* instance, int32_t seed, GenerationSettings settings, const void* method);
oiz_t orig_oiz = nullptr;
bool g_alreadyScanned = false;

bool hook_oiz(void* instance, int32_t seed, GenerationSettings settings, const void* method) {
    if (!g_alreadyScanned && instance != nullptr) {
        g_alreadyScanned = true;
        std::string baseDir = "/sdcard/Android/data/" + GetPackageName() + "/files";
        LOGI("Intercepted bjt::oiz! Saving logs to %s", baseDir.c_str());

        // 1. Dump reference seed 773021642
        if (orig_oiz(instance, 773021642, settings, method)) {
            bjm* res = *reinterpret_cast<bjm**>(reinterpret_cast<uintptr_t>(instance) + 0x68);
            if (res && res->zmw && res->zmw->items) {
                FILE* refFile = fopen((baseDir + "/gmm_spots_dump.txt").c_str(), "w");
                if (refFile) {
                    fprintf(refFile, "=== Reference Seed 773021642 ===\n");
                    for (int i = 0; i < res->zmw->size; ++i) {
                        Placement& p = res->zmw->items->vector[i];
                        fprintf(refFile, "%s (copy %d) -> %s\n",
                                ToUtf8(p.ItemId).c_str(), p.Copy, ToUtf8(p.SpotId).c_str());
                    }
                    fclose(refFile);
                }
            }
        }

        // 2. Scan seeds
        FILE* outFile = fopen((baseDir + "/gmm_best_seeds.txt").c_str(), "w");
        if (outFile) {
            fprintf(outFile, "Difficulty: %d | Extras: %d\n\n", settings.Difficulty, settings.Extras);

            for (int s = START_SEED; s <= END_SEED; ++s) {
                if (!orig_oiz(instance, s, settings, method)) continue;

                bjm* res = *reinterpret_cast<bjm**>(reinterpret_cast<uintptr_t>(instance) + 0x68);
                if (!res || !res->zmw || !res->zmw->items) continue;

                std::unordered_map<std::string, int> doorZones, sewerZones, carZones;
                std::vector<std::string> summary;

                int count = res->zmw->size;
                Placement* arr = res->zmw->items->vector;

                for (int i = 0; i < count; ++i) {
                    std::string item = ToUtf8(arr[i].ItemId);
                    std::string spot = ToUtf8(arr[i].SpotId);
                    std::string zone = GetZoneBucket(spot);

                    if (IsDoorItem(item))  { doorZones[zone]++;  summary.push_back("[DOOR] " + item + " @ " + spot); }
                    if (IsSewerItem(item)) { sewerZones[zone]++; summary.push_back("[SEWER] " + item + " @ " + spot); }
                    if (IsCarItem(item))   { carZones[zone]++;   summary.push_back("[CAR] " + item + " @ " + spot); }
                }

                int bestDoor = 0, bestSewer = 0, bestCar = 0;
                for (auto& kv : doorZones)  bestDoor  = std::max(bestDoor, kv.second);
                for (auto& kv : sewerZones) bestSewer = std::max(bestSewer, kv.second);
                for (auto& kv : carZones)   bestCar   = std::max(bestCar, kv.second);

                if (bestDoor >= MIN_SCORE_TO_SAVE || bestSewer >= MIN_SCORE_TO_SAVE || bestCar >= MIN_SCORE_TO_SAVE) {
                    fprintf(outFile, "SEED: %d | DoorCluster=%d SewerCluster=%d CarCluster=%d\n",
                            s, bestDoor, bestSewer, bestCar);
                    for (const auto& line : summary) {
                        fprintf(outFile, "   %s\n", line.c_str());
                    }
                    fprintf(outFile, "\n");
                }
            }
            fclose(outFile);
            LOGI("Scan complete!");
        }
    }

    return orig_oiz(instance, seed, settings, method);
}

void* InitThread(void*) {
    uintptr_t il2cppBase = 0;
    while (il2cppBase == 0) {
        FILE* maps = fopen("/proc/self/maps", "r");
        if (maps) {
            char line[512];
            while (fgets(line, sizeof(line), maps)) {
                if (strstr(line, "libil2cpp.so") && strstr(line, "r-xp")) {
                    il2cppBase = strtoull(line, nullptr, 16);
                    break;
                }
            }
            fclose(maps);
        }
        if (il2cppBase == 0) usleep(100000);
    }

    void* targetAddr = reinterpret_cast<void*>(il2cppBase + 0x2976544);
    DobbyHook(targetAddr, (void*)hook_oiz, (void**)&orig_oiz);
    return nullptr;
}

__attribute__((constructor))
void OnLoad() {
    pthread_t pt;
    pthread_create(&pt, nullptr, InitThread, nullptr);
}
