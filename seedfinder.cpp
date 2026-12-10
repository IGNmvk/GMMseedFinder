#include <jni.h>
#include <android/log.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>

#define LOG_TAG "GMM_SeedFinder"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

constexpr int START_SEED = 0;
constexpr int END_SEED   = 1000000;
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
    Il2CppArray<T>* items;
    int32_t size;
    int32_t version;
};

struct Placement {
    Il2CppString* ItemId;
    int32_t Copy;
    int32_t _pad;
    Il2CppString* SpotId;
};

struct bjm {
    void* klass;
    void* monitor;
    int32_t zmt;
    bool zmu;
    int32_t zmv;
    int32_t _pad;
    Il2CppList<Placement>* zmw;
    Il2CppString* zmx;
};

struct GenerationSettings {
    bool Extras;
    int32_t Difficulty;
};

struct Arm64Hook {
    uint8_t* target;
    uint8_t origBytes[16];

    void Install(void* targetAddr, void* replacementFn) {
        target = reinterpret_cast<uint8_t*>(targetAddr);
        memcpy(origBytes, target, 16);
        uintptr_t page = reinterpret_cast<uintptr_t>(target) & ~0xFFFULL;
        if (mprotect(reinterpret_cast<void*>(page), 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
            uint32_t* code = reinterpret_cast<uint32_t*>(target);
            code[0] = 0x58000050; // LDR X16, #8
            code[1] = 0xD61F0200; // BR X16
            *reinterpret_cast<uint64_t*>(&code[2]) = reinterpret_cast<uint64_t>(replacementFn);
            __builtin___clear_cache(reinterpret_cast<char*>(target), reinterpret_cast<char*>(target + 16));
        }
    }

    void RestoreOrig() {
        uintptr_t page = reinterpret_cast<uintptr_t>(target) & ~0xFFFULL;
        if (mprotect(reinterpret_cast<void*>(page), 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
            memcpy(target, origBytes, 16);
            __builtin___clear_cache(reinterpret_cast<char*>(target), reinterpret_cast<char*>(target + 16));
        }
    }
};

Arm64Hook g_oizHook;
using oiz_t = bool (*)(void* instance, int32_t seed, GenerationSettings settings, const void* method);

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

bool hook_oiz(void* instance, int32_t seed, GenerationSettings settings, const void* method) {
    // Permanently restore original bytes on first trigger so the game runs untouched afterward
    g_oizHook.RestoreOrig();
    oiz_t real_oiz = reinterpret_cast<oiz_t>(g_oizHook.target);

    if (instance != nullptr) {
        std::string baseDir = "/sdcard/Android/data/" + GetPackageName() + "/files";
        mkdir(baseDir.c_str(), 0777);
        LOGI("Intercepted bjt::oiz! Saving logs to %s", baseDir.c_str());

        if (real_oiz(instance, 773021642, settings, method)) {
            bjm* res = *reinterpret_cast<bjm**>(reinterpret_cast<uintptr_t>(instance) + 0x68);
            if (res && res->zmw && res->zmw->items && res->zmw->size > 0) {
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

        FILE* outFile = fopen((baseDir + "/gmm_best_seeds.txt").c_str(), "w");
        if (outFile) {
            fprintf(outFile, "Difficulty: %d | Extras: %d\n\n", settings.Difficulty, settings.Extras);

            for (int s = START_SEED; s <= END_SEED; ++s) {
                if (!real_oiz(instance, s, settings, method)) continue;

                bjm* res = *reinterpret_cast<bjm**>(reinterpret_cast<uintptr_t>(instance) + 0x68);
                if (!res || !res->zmw || !res->zmw->items || res->zmw->size <= 0) continue;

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

    return real_oiz(instance, seed, settings, method);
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
    g_oizHook.Install(targetAddr, reinterpret_cast<void*>(hook_oiz));
    return nullptr;
}

__attribute__((constructor))
void OnLoad() {
    pthread_t pt;
    pthread_create(&pt, nullptr, InitThread, nullptr);
}
