#include <cstring>
#include <cstdint>
#include <strings.h>
#include <fstream>
#include <string>
#include <vector>
#include <mutex>
#include <unistd.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/system_properties.h>
#include <GLES2/gl2.h>
#include <EGL/egl.h>
#include "zygisk.hpp"

using zygisk::Api;
using zygisk::AppSpecializeArgs;

static std::string g_fake_gpu;
static std::vector<uint8_t> g_fake_drmid;
static bool g_hide_vivo = false;
static std::mutex g_hook_mtx;

// ---- 0. 工具：64位十六进制转32字节数组 & vivo 残留属性匹配 ----
static int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static std::vector<uint8_t> hexToBytes(const std::string& hex) {
    std::vector<uint8_t> out;
    if (hex.size() < 32 || (hex.size() % 2) != 0) return out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = hexNibble(hex[i]);
        int lo = hexNibble(hex[i + 1]);
        if (hi < 0 || lo < 0) { out.clear(); return out; }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

static bool isHiddenVivoProp(const char* name) {
    if (!name || !*name) return false;
    return strncmp(name, "ro.vivo.", 8) == 0 ||
           strcmp(name, "persist.sys.identifierid.supported") == 0 ||
           strncmp(name, "ro.hardware.bbk", 15) == 0 ||
           strncmp(name, "ro.product.model.bbk", 20) == 0;
}

// ---- 1. OpenGL / EGL / Vulkan GPU 伪装 Hook ----
static const GLubyte* (*orig_glGetString)(GLenum name) = nullptr;
static const GLubyte* my_glGetString(GLenum name) {
    if (name == GL_RENDERER && !g_fake_gpu.empty()) {
        return reinterpret_cast<const GLubyte*>(g_fake_gpu.c_str());
    }
    if (orig_glGetString) return orig_glGetString(name);
    auto fn = reinterpret_cast<decltype(orig_glGetString)>(dlsym(RTLD_NEXT, "glGetString"));
    return fn ? fn(name) : nullptr;
}

static __eglMustCastToProperFunctionPointerType (*orig_eglGetProcAddress)(const char* procname) = nullptr;
static __eglMustCastToProperFunctionPointerType my_eglGetProcAddress(const char* procname) {
    auto fn = orig_eglGetProcAddress
        ? orig_eglGetProcAddress
        : reinterpret_cast<decltype(orig_eglGetProcAddress)>(dlsym(RTLD_NEXT, "eglGetProcAddress"));
    auto res = fn ? fn(procname) : nullptr;
    if (procname && strcmp(procname, "glGetString") == 0 && res) {
        if (!orig_glGetString) orig_glGetString = reinterpret_cast<decltype(orig_glGetString)>(res);
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(my_glGetString);
    }
    return res;
}

struct VkPhysicalDevicePropertiesStub {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
};
struct VkPhysicalDeviceProperties2Stub {
    uint32_t sType;
    void* pNext;
    VkPhysicalDevicePropertiesStub properties;
};

static void (*orig_vkGetProps)(void* physDev, VkPhysicalDevicePropertiesStub* pProps) = nullptr;
static void my_vkGetProps(void* physDev, VkPhysicalDevicePropertiesStub* pProps) {
    auto fn = orig_vkGetProps
        ? orig_vkGetProps
        : reinterpret_cast<decltype(orig_vkGetProps)>(dlsym(RTLD_NEXT, "vkGetPhysicalDeviceProperties"));
    if (fn) fn(physDev, pProps);
    if (pProps && !g_fake_gpu.empty()) {
        std::strncpy(pProps->deviceName, g_fake_gpu.c_str(), sizeof(pProps->deviceName) - 1);
        pProps->deviceName[sizeof(pProps->deviceName) - 1] = '\0';
    }
}

static void (*orig_vkGetProps2)(void* physDev, VkPhysicalDeviceProperties2Stub* pProps) = nullptr;
static void my_vkGetProps2(void* physDev, VkPhysicalDeviceProperties2Stub* pProps) {
    auto fn = orig_vkGetProps2
        ? orig_vkGetProps2
        : reinterpret_cast<decltype(orig_vkGetProps2)>(dlsym(RTLD_NEXT, "vkGetPhysicalDeviceProperties2"));
    if (fn) fn(physDev, pProps);
    if (pProps && !g_fake_gpu.empty()) {
        std::strncpy(pProps->properties.deviceName, g_fake_gpu.c_str(), sizeof(pProps->properties.deviceName) - 1);
        pProps->properties.deviceName[sizeof(pProps->properties.deviceName) - 1] = '\0';
    }
}

using PFN_vkVoidFunction = void (*)();
static PFN_vkVoidFunction (*orig_vkGetInstanceProcAddr)(void* instance, const char* pName) = nullptr;
static PFN_vkVoidFunction my_vkGetInstanceProcAddr(void* instance, const char* pName) {
    auto fn = orig_vkGetInstanceProcAddr
        ? orig_vkGetInstanceProcAddr
        : reinterpret_cast<decltype(orig_vkGetInstanceProcAddr)>(dlsym(RTLD_NEXT, "vkGetInstanceProcAddr"));
    auto res = fn ? fn(instance, pName) : nullptr;
    if (pName && res) {
        if (strcmp(pName, "vkGetPhysicalDeviceProperties") == 0) {
            if (!orig_vkGetProps) orig_vkGetProps = reinterpret_cast<decltype(orig_vkGetProps)>(res);
            return reinterpret_cast<PFN_vkVoidFunction>(my_vkGetProps);
        }
        if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0 || strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) {
            if (!orig_vkGetProps2) orig_vkGetProps2 = reinterpret_cast<decltype(orig_vkGetProps2)>(res);
            return reinterpret_cast<PFN_vkVoidFunction>(my_vkGetProps2);
        }
    }
    return res;
}

// ---- 2. Widevine DRM ID 伪装 Hook (Java MediaDrm + NDK AMediaDrm) ----
static jbyteArray (*orig_MediaDrm_getPropertyByteArray)(JNIEnv* env, jobject thiz, jstring jPropName) = nullptr;
static jbyteArray my_MediaDrm_getPropertyByteArray(JNIEnv* env, jobject thiz, jstring jPropName) {
    if (!g_fake_drmid.empty() && jPropName != nullptr) {
        const char* prop = env->GetStringUTFChars(jPropName, nullptr);
        bool isDrmId = (prop != nullptr && strcmp(prop, "deviceUniqueId") == 0);
        if (prop) env->ReleaseStringUTFChars(jPropName, prop);
        if (isDrmId) {
            jbyteArray arr = env->NewByteArray(static_cast<jsize>(g_fake_drmid.size()));
            if (arr) {
                env->SetByteArrayRegion(arr, 0, static_cast<jsize>(g_fake_drmid.size()),
                                        reinterpret_cast<const jbyte*>(g_fake_drmid.data()));
                return arr;
            }
        }
    }
    return orig_MediaDrm_getPropertyByteArray ? orig_MediaDrm_getPropertyByteArray(env, thiz, jPropName) : nullptr;
}

struct AMediaDrmByteArrayStub {
    const uint8_t* ptr;
    size_t length;
};
static int (*orig_AMediaDrm_getPropertyByteArray)(void* drm, const char* propertyName, AMediaDrmByteArrayStub* propertyValue) = nullptr;
static int my_AMediaDrm_getPropertyByteArray(void* drm, const char* propertyName, AMediaDrmByteArrayStub* propertyValue) {
    if (!g_fake_drmid.empty() && propertyName && strcmp(propertyName, "deviceUniqueId") == 0 && propertyValue) {
        propertyValue->ptr = g_fake_drmid.data();
        propertyValue->length = g_fake_drmid.size();
        return 0; // AMEDIA_OK
    }
    auto fn = orig_AMediaDrm_getPropertyByteArray
        ? orig_AMediaDrm_getPropertyByteArray
        : reinterpret_cast<decltype(orig_AMediaDrm_getPropertyByteArray)>(dlsym(RTLD_NEXT, "AMediaDrm_getPropertyByteArray"));
    return fn ? fn(drm, propertyName, propertyValue) : -1;
}

// ---- 3. 进程内隐藏 vivo 专属属性（仅非 vivo/iQOO 伪装且在白名单内生效，不影响系统服务）----
static int (*orig_sysprop_get)(const char* name, char* value) = nullptr;
static int my_sysprop_get(const char* name, char* value) {
    if (g_hide_vivo && isHiddenVivoProp(name)) {
        if (value) value[0] = '\0';
        return 0;
    }
    auto fn = orig_sysprop_get
        ? orig_sysprop_get
        : reinterpret_cast<decltype(orig_sysprop_get)>(dlsym(RTLD_NEXT, "__system_property_get"));
    return fn ? fn(name, value) : 0;
}

static const prop_info* (*orig_sysprop_find)(const char* name) = nullptr;
static const prop_info* my_sysprop_find(const char* name) {
    if (g_hide_vivo && isHiddenVivoProp(name)) {
        return nullptr;
    }
    auto fn = orig_sysprop_find
        ? orig_sysprop_find
        : reinterpret_cast<decltype(orig_sysprop_find)>(dlsym(RTLD_NEXT, "__system_property_find"));
    return fn ? fn(name) : nullptr;
}

static jstring (*orig_SP_native_get)(JNIEnv* env, jclass clazz, jstring keyJ, jstring defJ) = nullptr;
static jstring my_SP_native_get(JNIEnv* env, jclass clazz, jstring keyJ, jstring defJ) {
    if (g_hide_vivo && keyJ != nullptr) {
        const char* key = env->GetStringUTFChars(keyJ, nullptr);
        bool hide = isHiddenVivoProp(key);
        if (key) env->ReleaseStringUTFChars(keyJ, key);
        if (hide) {
            return defJ ? defJ : env->NewStringUTF("");
        }
    }
    return orig_SP_native_get ? orig_SP_native_get(env, clazz, keyJ, defJ) : defJ;
}

static jint (*orig_SP_native_get_int)(JNIEnv* env, jclass clazz, jstring keyJ, jint defJ) = nullptr;
static jint my_SP_native_get_int(JNIEnv* env, jclass clazz, jstring keyJ, jint defJ) {
    if (g_hide_vivo && keyJ != nullptr) {
        const char* key = env->GetStringUTFChars(keyJ, nullptr);
        bool hide = isHiddenVivoProp(key);
        if (key) env->ReleaseStringUTFChars(keyJ, key);
        if (hide) return defJ;
    }
    return orig_SP_native_get_int ? orig_SP_native_get_int(env, clazz, keyJ, defJ) : defJ;
}

static jboolean (*orig_SP_native_get_boolean)(JNIEnv* env, jclass clazz, jstring keyJ, jboolean defJ) = nullptr;
static jboolean my_SP_native_get_boolean(JNIEnv* env, jclass clazz, jstring keyJ, jboolean defJ) {
    if (g_hide_vivo && keyJ != nullptr) {
        const char* key = env->GetStringUTFChars(keyJ, nullptr);
        bool hide = isHiddenVivoProp(key);
        if (key) env->ReleaseStringUTFChars(keyJ, key);
        if (hide) return defJ;
    }
    return orig_SP_native_get_boolean ? orig_SP_native_get_boolean(env, clazz, keyJ, defJ) : defJ;
}

// ---- 4. 轻量自包含 ELF64 GOT/PLT 改写（仅改数据段指针，不碰 .text 代码段）----
static bool patchGotEntry(void** gotSlot, void* newFn, void** outOrig) {
    if (!gotSlot || *gotSlot == newFn) return false;
    uintptr_t pageSize = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    uintptr_t pageStart = reinterpret_cast<uintptr_t>(gotSlot) & ~(pageSize - 1);
    if (mprotect(reinterpret_cast<void*>(pageStart), pageSize, PROT_READ | PROT_WRITE) != 0) {
        return false;
    }
    if (outOrig && !*outOrig) *outOrig = *gotSlot;
    *gotSlot = newFn;
    mprotect(reinterpret_cast<void*>(pageStart), pageSize, PROT_READ);
    return true;
}

static bool isTargetEngineLib(const char* path) {
    if (!path || !*path) return false;
    return strstr(path, "/data/app/") != nullptr ||
           strstr(path, "libUE4") != nullptr ||
           strstr(path, "libUnreal") != nullptr ||
           strstr(path, "libunity") != nullptr ||
           strstr(path, "libil2cpp") != nullptr ||
           strstr(path, "libtgpa") != nullptr ||
           strstr(path, "libgcloud") != nullptr ||
           strstr(path, "libandroid_runtime") != nullptr;
}

static int phdrCallback(struct dl_phdr_info* info, size_t, void*) {
    if (!isTargetEngineLib(info->dlpi_name)) return 0;

    const ElfW(Dyn)* dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const ElfW(Dyn)*>(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return 0;

    const ElfW(Sym)* symtab = nullptr;
    const char* strtab = nullptr;
    const ElfW(Rela)* jmprel = nullptr;
    size_t jmprel_sz = 0;
    const ElfW(Rela)* rela = nullptr;
    size_t rela_sz = 0;

    for (; dyn->d_tag != DT_NULL; ++dyn) {
        switch (dyn->d_tag) {
            case DT_SYMTAB:   symtab = reinterpret_cast<const ElfW(Sym)*>(dyn->d_un.d_ptr); break;
            case DT_STRTAB:   strtab = reinterpret_cast<const char*>(dyn->d_un.d_ptr); break;
            case DT_JMPREL:   jmprel = reinterpret_cast<const ElfW(Rela)*>(dyn->d_un.d_ptr); break;
            case DT_PLTRELSZ: jmprel_sz = dyn->d_un.d_val; break;
            case DT_RELA:     rela = reinterpret_cast<const ElfW(Rela)*>(dyn->d_un.d_ptr); break;
            case DT_RELASZ:   rela_sz = dyn->d_un.d_val; break;
        }
    }
    if (!symtab || !strtab) return 0;

    auto scanRela = [&](const ElfW(Rela)* table, size_t sz) {
        if (!table || sz == 0) return;
        size_t count = sz / sizeof(ElfW(Rela));
        for (size_t i = 0; i < count; ++i) {
            uint32_t r_type = ELF64_R_TYPE(table[i].r_info);
            if (r_type != R_AARCH64_JUMP_SLOT && r_type != R_AARCH64_GLOB_DAT) continue;
            uint32_t symIdx = ELF64_R_SYM(table[i].r_info);
            const char* name = strtab + symtab[symIdx].st_name;
            void** slot = reinterpret_cast<void**>(info->dlpi_addr + table[i].r_offset);

            if (!g_fake_gpu.empty()) {
                if (strcmp(name, "glGetString") == 0) {
                    patchGotEntry(slot, (void*)my_glGetString, (void**)&orig_glGetString);
                } else if (strcmp(name, "eglGetProcAddress") == 0) {
                    patchGotEntry(slot, (void*)my_eglGetProcAddress, (void**)&orig_eglGetProcAddress);
                } else if (strcmp(name, "vkGetPhysicalDeviceProperties") == 0) {
                    patchGotEntry(slot, (void*)my_vkGetProps, (void**)&orig_vkGetProps);
                } else if (strcmp(name, "vkGetPhysicalDeviceProperties2") == 0) {
                    patchGotEntry(slot, (void*)my_vkGetProps2, (void**)&orig_vkGetProps2);
                } else if (strcmp(name, "vkGetInstanceProcAddr") == 0) {
                    patchGotEntry(slot, (void*)my_vkGetInstanceProcAddr, (void**)&orig_vkGetInstanceProcAddr);
                }
            }
            if (!g_fake_drmid.empty() && strcmp(name, "AMediaDrm_getPropertyByteArray") == 0) {
                patchGotEntry(slot, (void*)my_AMediaDrm_getPropertyByteArray, (void**)&orig_AMediaDrm_getPropertyByteArray);
            }
            if (g_hide_vivo) {
                if (strcmp(name, "__system_property_get") == 0) {
                    patchGotEntry(slot, (void*)my_sysprop_get, (void**)&orig_sysprop_get);
                } else if (strcmp(name, "__system_property_find") == 0) {
                    patchGotEntry(slot, (void*)my_sysprop_find, (void**)&orig_sysprop_find);
                }
            }
        }
    };

    scanRela(jmprel, jmprel_sz);
    scanRela(rela, rela_sz);
    return 0;
}

static void patchLoadedGameLibs() {
    std::lock_guard<std::mutex> lk(g_hook_mtx);
    dl_iterate_phdr(phdrCallback, nullptr);
}

// ---- 5. 拦截 dlopen / android_dlopen_ext，在应用 .so 加载完成后自动补挂 GOT ----
static void* (*orig_android_dlopen_ext)(const char* filename, int flag, const void* extinfo) = nullptr;
static void* my_android_dlopen_ext(const char* filename, int flag, const void* extinfo) {
    void* handle = orig_android_dlopen_ext ? orig_android_dlopen_ext(filename, flag, extinfo) : nullptr;
    if (handle && isTargetEngineLib(filename)) {
        patchLoadedGameLibs();
    }
    return handle;
}

static void* (*orig_dlopen)(const char* filename, int flag) = nullptr;
static void* my_dlopen(const char* filename, int flag) {
    void* handle = orig_dlopen ? orig_dlopen(filename, flag) : nullptr;
    if (handle && isTargetEngineLib(filename)) {
        patchLoadedGameLibs();
    }
    return handle;
}

static void hookLibByName(Api* api, const char* libName, const char* sym, void* newFn, void** oldFn) {
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        if (line.find(libName) == std::string::npos) continue;
        unsigned int major = 0, minor = 0;
        ino_t inode = 0;
        if (sscanf(line.c_str(), "%*x-%*x %*4s %*x %x:%x %lu", &major, &minor, &inode) == 3 && inode > 0) {
            dev_t dev = makedev(major, minor);
            api->pltHookRegister(dev, inode, sym, newFn, oldFn);
            break;
        }
    }
}

// ---- 6. Root Companion：联动 sys_display_opt 配置、白名单、DRM ID 与 vivo 属性隐藏 ----
static std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static void writeStr(int fd, const std::string& s) {
    uint32_t len = static_cast<uint32_t>(s.size());
    write(fd, &len, sizeof(len));
    if (len > 0) write(fd, s.data(), len);
}

static std::string readStr(int fd, uint32_t maxLen) {
    uint32_t len = 0;
    if (read(fd, &len, sizeof(len)) != sizeof(len) || len == 0 || len > maxLen) return "";
    std::string s(len, '\0');
    if (read(fd, s.data(), len) != static_cast<ssize_t>(len)) return "";
    return s;
}

static void companion_handler(int fd) {
    std::string pkg = readStr(fd, 256);
    if (pkg.empty()) return;

    bool spoof_on = false, soc_on = false, drmid_on = false;
    std::string drmid_hex;
    std::ifstream cfg("/data/adb/sys_display_opt/config.conf");
    std::string line;
    while (std::getline(cfg, line)) {
        line = trim(line);
        if (line == "SPOOF_ENABLED=1") spoof_on = true;
        else if (line == "SPOOF_SOC=1") soc_on = true;
        else if (line == "SPOOF_DRMID=1") drmid_on = true;
        else if (line.rfind("DRMID_HEX=", 0) == 0) drmid_hex = trim(line.substr(10));
    }

    bool in_wl = false;
    if (spoof_on) {
        std::ifstream wl("/data/adb/sys_display_opt/whitelist.txt");
        while (std::getline(wl, line)) {
            if (trim(line) == pkg) { in_wl = true; break; }
        }
    }

    std::string target_gpu;
    std::string target_drmid;
    std::string hide_vivo = "0";
    if (in_wl) {
        if (soc_on) {
            char soc[PROP_VALUE_MAX] = {0};
            __system_property_get("ro.soc.model", soc);
            if (strcmp(soc, "SM8850") == 0) target_gpu = "Adreno (TM) 840";
            else if (strcmp(soc, "SM8975") == 0) target_gpu = "Adreno (TM) 850";
        }
        if (drmid_on && drmid_hex.size() == 64) {
            target_drmid = drmid_hex;
        }
        char brand[PROP_VALUE_MAX] = {0};
        __system_property_get("ro.product.brand", brand);
        if (brand[0] != '\0' && strcasecmp(brand, "vivo") != 0 && strcasecmp(brand, "iQOO") != 0) {
            hide_vivo = "1";
        }
    }

    writeStr(fd, target_gpu);
    writeStr(fd, target_drmid);
    writeStr(fd, hide_vivo);
}

// ---- 7. Zygisk 模块入口 ----
class SysDispGpuSpoof : public zygisk::ModuleBase {
public:
    void onLoad(Api* api, JNIEnv* env) override {
        this->api = api;
        this->env = env;
    }

    void preAppSpecialize(AppSpecializeArgs* args) override {
        const char* pkg = env->GetStringUTFChars(args->nice_name, nullptr);
        std::string pkg_str = pkg ? pkg : "";
        if (pkg) env->ReleaseStringUTFChars(args->nice_name, pkg);

        int fd = api->connectCompanion();
        if (fd >= 0 && !pkg_str.empty()) {
            writeStr(fd, pkg_str);
            g_fake_gpu = readStr(fd, 128);
            std::string drmHex = readStr(fd, 128);
            if (!drmHex.empty()) g_fake_drmid = hexToBytes(drmHex);
            std::string hv = readStr(fd, 8);
            g_hide_vivo = (hv == "1");
            close(fd);
        }

        if (g_fake_gpu.empty() && g_fake_drmid.empty() && !g_hide_vivo) {
            api->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
        }
    }

    void postAppSpecialize(const AppSpecializeArgs*) override {
        if (g_fake_gpu.empty() && g_fake_drmid.empty() && !g_hide_vivo) return;

        // 1. Java 层 Widevine MediaDrm.getPropertyByteArray Hook
        if (!g_fake_drmid.empty()) {
            JNINativeMethod methods[] = {
                {"getPropertyByteArray", "(Ljava/lang/String;)[B", (void*)my_MediaDrm_getPropertyByteArray}
            };
            api->hookJniNativeMethods(env, "android/media/MediaDrm", methods, 1);
            orig_MediaDrm_getPropertyByteArray = reinterpret_cast<decltype(orig_MediaDrm_getPropertyByteArray)>(methods[0].fnPtr);
        }

        // 2. Java 层 SystemProperties 隐藏 vivo 专属属性（仅白名单非 vivo 伪装进程生效）
        if (g_hide_vivo) {
            JNINativeMethod spMethods[] = {
                {"native_get", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", (void*)my_SP_native_get},
                {"native_get_int", "(Ljava/lang/String;I)I", (void*)my_SP_native_get_int},
                {"native_get_boolean", "(Ljava/lang/String;Z)Z", (void*)my_SP_native_get_boolean}
            };
            api->hookJniNativeMethods(env, "android/os/SystemProperties", spMethods, 3);
            orig_SP_native_get = reinterpret_cast<decltype(orig_SP_native_get)>(spMethods[0].fnPtr);
            orig_SP_native_get_int = reinterpret_cast<decltype(orig_SP_native_get_int)>(spMethods[1].fnPtr);
            orig_SP_native_get_boolean = reinterpret_cast<decltype(orig_SP_native_get_boolean)>(spMethods[2].fnPtr);
        }

        // 3. 拦截调用方加载应用/引擎 .so 的入口（延迟补挂 GPU、NDK AMediaDrm 与 Native 属性隐藏）
        hookLibByName(api, "libnativeloader.so", "android_dlopen_ext", (void*)my_android_dlopen_ext, (void**)&orig_android_dlopen_ext);
        hookLibByName(api, "libart.so", "dlopen", (void*)my_dlopen, (void**)&orig_dlopen);
        if (!g_fake_gpu.empty()) {
            hookLibByName(api, "libandroid_runtime.so", "glGetString", (void*)my_glGetString, (void**)&orig_glGetString);
        }
        api->pltHookCommit();

        // 4. 扫描当前已加载库
        patchLoadedGameLibs();
    }

private:
    Api* api = nullptr;
    JNIEnv* env = nullptr;
};

REGISTER_ZYGISK_MODULE(SysDispGpuSpoof)
REGISTER_ZYGISK_COMPANION(companion_handler)
