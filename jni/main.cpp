#include <cstring>
#include <cstdint>
#include <fstream>
#include <string>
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
static std::mutex g_hook_mtx;

// ---- 1. OpenGL / EGL / Vulkan Hook 回调 ----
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

// ---- 2. 轻量自包含 ELF64 GOT/PLT 改写（仅改数据段指针，不碰 .text 代码段）----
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
    };

    scanRela(jmprel, jmprel_sz);
    scanRela(rela, rela_sz);
    return 0;
}

static void patchLoadedGameLibs() {
    std::lock_guard<std::mutex> lk(g_hook_mtx);
    dl_iterate_phdr(phdrCallback, nullptr);
}

// ---- 3. 拦截 dlopen / android_dlopen_ext，在游戏引擎 .so 加载完成后自动补挂 GOT ----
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

// ---- 4. Root Companion：联动 sys_display_opt 配置与白名单 ----
static std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static void companion_handler(int fd) {
    uint32_t len = 0;
    if (read(fd, &len, sizeof(len)) != sizeof(len) || len == 0 || len > 256) return;
    std::string pkg(len, '\0');
    if (read(fd, pkg.data(), len) != static_cast<ssize_t>(len)) return;

    bool spoof_on = false, soc_on = false;
    std::ifstream cfg("/data/adb/sys_display_opt/config.conf");
    std::string line;
    while (std::getline(cfg, line)) {
        line = trim(line);
        if (line == "SPOOF_ENABLED=1") spoof_on = true;
        else if (line == "SPOOF_SOC=1") soc_on = true;
    }

    bool in_wl = false;
    if (spoof_on && soc_on) {
        std::ifstream wl("/data/adb/sys_display_opt/whitelist.txt");
        while (std::getline(wl, line)) {
            if (trim(line) == pkg) { in_wl = true; break; }
        }
    }

    // SM8750 (如一加 15 / PLQ110) 与物理 Adreno 830 天生一致，返回空字符串触发自动卸载实现零注入
    std::string target_gpu;
    if (in_wl) {
        char soc[PROP_VALUE_MAX] = {0};
        __system_property_get("ro.soc.model", soc);
        if (strcmp(soc, "SM8850") == 0) target_gpu = "Adreno (TM) 840";
        else if (strcmp(soc, "SM8975") == 0) target_gpu = "Adreno (TM) 850";
    }

    uint32_t out_len = static_cast<uint32_t>(target_gpu.size());
    write(fd, &out_len, sizeof(out_len));
    if (out_len > 0) write(fd, target_gpu.data(), out_len);
}

// ---- 5. Zygisk 模块入口 ----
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
            uint32_t len = static_cast<uint32_t>(pkg_str.size());
            write(fd, &len, sizeof(len));
            write(fd, pkg_str.data(), len);
            uint32_t out_len = 0;
            if (read(fd, &out_len, sizeof(out_len)) == sizeof(out_len) && out_len > 0 && out_len < 128) {
                g_fake_gpu.resize(out_len);
                if (read(fd, g_fake_gpu.data(), out_len) != static_cast<ssize_t>(out_len)) {
                    g_fake_gpu.clear();
                }
            }
            close(fd);
        }

        if (g_fake_gpu.empty()) {
            api->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
        }
    }

    void postAppSpecialize(const AppSpecializeArgs*) override {
        if (g_fake_gpu.empty()) return;
        // 1. 拦截调用方加载引擎 .so 的入口（支持延迟加载的 libUE4.so / libUnreal.so）
        hookLibByName(api, "libnativeloader.so", "android_dlopen_ext", (void*)my_android_dlopen_ext, (void**)&orig_android_dlopen_ext);
        hookLibByName(api, "libart.so", "dlopen", (void*)my_dlopen, (void**)&orig_dlopen);
        // 2. 拦截 Java 层 GLES20.glGetString 调用方
        hookLibByName(api, "libandroid_runtime.so", "glGetString", (void*)my_glGetString, (void**)&orig_glGetString);
        api->pltHookCommit();
        // 3. 顺手扫描已加载的库
        patchLoadedGameLibs();
    }

private:
    Api* api = nullptr;
    JNIEnv* env = nullptr;
};

REGISTER_ZYGISK_MODULE(SysDispGpuSpoof)
REGISTER_ZYGISK_COMPANION(companion_handler)
