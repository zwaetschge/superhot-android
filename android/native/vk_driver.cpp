// Custom Vulkan driver loader via libadrenotools (BSD-2-Clause) + safe System fallback.
// Supports: Auto (bundled Turnip on Adreno 6xx if present, else System), Bundled Turnip,
// System Vulkan, and user-imported Custom drivers (Adrenotools .zip / raw .so in drivers/).
#include <android/log.h>
#include <dlfcn.h>
#include <unistd.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vulkan/vulkan.h>

#ifdef SH_ADRENOTOOLS
#include <adrenotools/driver.h>
#endif

static std::string g_cfg_mode = "auto";
static std::string g_cfg_dir;
static std::string g_cfg_lib;
static std::string g_cfg_name;
static std::string g_cfg_temp;

static char g_vk_summary[384] = "Vulkan driver: System (default)";
static char g_gpu_summary[192] = "unknown";
static void *g_vk_handle = nullptr;
static bool g_vk_initialized = false;

static void set_summary(const std::string &s) {
    std::snprintf(g_vk_summary, sizeof(g_vk_summary), "%s", s.c_str());
    __android_log_print(ANDROID_LOG_INFO, "SUPERHOT", "%s", g_vk_summary);
}

static bool probe_driver_adapter(void *gipa_raw, std::string *out_name, uint32_t *out_vendor) {
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipa_raw);
    if (!gipa) return false;
    auto create_inst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!create_inst) return false;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (create_inst(&ici, nullptr, &inst) != VK_SUCCESS || !inst) return false;
    auto enum_devs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    auto destroy_inst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    uint32_t count = 0;
    bool ok = enum_devs && enum_devs(inst, &count, nullptr) == VK_SUCCESS && count > 0;
    if (ok && get_props) {
        VkPhysicalDevice dev = VK_NULL_HANDLE;
        uint32_t one = 1;
        if (enum_devs(inst, &one, &dev) == VK_SUCCESS && dev != VK_NULL_HANDLE) {
            VkPhysicalDeviceProperties props{};
            get_props(dev, &props);
            if (out_name) *out_name = props.deviceName;
            if (out_vendor) *out_vendor = props.vendorID;
        }
    }
    if (destroy_inst) destroy_inst(inst, nullptr);
    return ok;
}

static std::string read_kgsl_model() {
    FILE *fp = std::fopen("/sys/class/kgsl/kgsl-3d0/gpu_model", "r");
    if (!fp) return {};
    char buf[128]{};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) --n;
    return std::string(buf, n);
}

static std::string query_system_gpu(uint32_t *out_vendor) {
    if (out_vendor) *out_vendor = 0;
    void *sys = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!sys) return {};
    void *gipa = dlsym(sys, "vkGetInstanceProcAddr");
    std::string name;
    probe_driver_adapter(gipa, &name, out_vendor);
    dlclose(sys);
    return name;
}

static bool is_adreno_6xx(const std::string &raw, uint32_t vendor_id) {
    if (vendor_id != 0 && vendor_id != 0x5143) return false;
    std::string lower;
    lower.reserve(raw.size());
    for (char c : raw) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    size_t pos = lower.find("adreno");
    if (pos == std::string::npos) return false;
    pos += 6;
    while (pos < lower.size() && !std::isdigit(static_cast<unsigned char>(lower[pos]))) ++pos;
    return pos < lower.size() && lower[pos] == '6';
}

static std::string detect_gpu(uint32_t *out_vendor) {
    uint32_t vid = 0;
    std::string gpu = read_kgsl_model();
    if (gpu.empty()) {
        gpu = query_system_gpu(&vid);
    } else {
        query_system_gpu(&vid);
    }
    if (out_vendor) *out_vendor = vid;
    if (!gpu.empty()) {
        std::snprintf(g_gpu_summary, sizeof(g_gpu_summary), "%s", gpu.c_str());
    }
    return gpu;
}

extern "C" void sh_vk_configure_driver(
    const char *mode, const char *drv_dir, const char *drv_lib,
    const char *drv_name, const char *temp_dir) {
    g_cfg_mode = (mode && *mode) ? mode : "auto";
    g_cfg_dir  = (drv_dir && *drv_dir) ? drv_dir : "";
    g_cfg_lib  = (drv_lib && *drv_lib) ? drv_lib : "";
    g_cfg_name = (drv_name && *drv_name) ? drv_name : "";
    g_cfg_temp = (temp_dir && *temp_dir) ? temp_dir : "";
    __android_log_print(ANDROID_LOG_INFO, "SUPERHOT",
        "[VK] configured driver mode='%s' name='%s' dir='%s' lib='%s'",
        g_cfg_mode.c_str(), g_cfg_name.c_str(), g_cfg_dir.c_str(), g_cfg_lib.c_str());
}

extern "C" const char *sh_vk_driver_summary(void) { return g_vk_summary; }
extern "C" const char *sh_vk_gpu_summary(void) { return g_gpu_summary; }

extern "C" void *sh_vk_load_driver(void) {
    if (g_vk_initialized && g_vk_handle) return g_vk_handle;
    g_vk_initialized = true;

    uint32_t vendor_id = 0;
    std::string detected_gpu = detect_gpu(&vendor_id);

    std::string hooks;
    Dl_info dli{};
    if (dladdr(reinterpret_cast<const void *>(&sh_vk_load_driver), &dli) && dli.dli_fname) {
        hooks = dli.dli_fname;
        auto slash = hooks.rfind('/');
        if (slash != std::string::npos) hooks.resize(slash + 1);
        else hooks.clear();
    }

    std::string drv_dir, drv_lib, label;
    if (g_cfg_mode == "system") {
        set_summary("Vulkan driver: System (manual, gpu='" + detected_gpu + "')");
        g_vk_handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        return g_vk_handle;
    } else if (g_cfg_mode == "custom" && !g_cfg_dir.empty() && !g_cfg_lib.empty()) {
        drv_dir = g_cfg_dir;
        drv_lib = g_cfg_lib;
        label = g_cfg_name.empty() ? drv_lib : g_cfg_name;
    } else {
        std::string bundled = hooks + "libvulkan_turnip.so";
        bool has_turnip = !hooks.empty() && access(bundled.c_str(), R_OK) == 0;
        if (g_cfg_mode == "turnip") {
            if (has_turnip) {
                drv_dir = hooks;
                drv_lib = "libvulkan_turnip.so";
                label = "Bundled Turnip";
            } else {
                set_summary("Vulkan driver: System (no bundled Turnip, gpu='" + detected_gpu + "')");
                g_vk_handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
                return g_vk_handle;
            }
        } else {
            if (has_turnip && is_adreno_6xx(detected_gpu, vendor_id)) {
                drv_dir = hooks;
                drv_lib = "libvulkan_turnip.so";
                label = "Bundled Turnip (auto)";
            } else {
                set_summary("Vulkan driver: System (auto, gpu='" + detected_gpu + "')");
                g_vk_handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
                return g_vk_handle;
            }
        }
    }

    if (!drv_dir.empty() && drv_dir.back() != '/') drv_dir += '/';
    std::string full_path = drv_dir + drv_lib;

    void *h = nullptr;
#ifdef SH_ADRENOTOOLS
    if (!hooks.empty()) {
        h = adrenotools_open_libvulkan(
            RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM,
            g_cfg_temp.empty() ? nullptr : g_cfg_temp.c_str(),
            hooks.c_str(), drv_dir.c_str(), drv_lib.c_str(), nullptr, nullptr);
    }
#endif
    if (!h) {
        h = dlopen(full_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
    if (h) {
        void *gipa = dlsym(h, "vkGetInstanceProcAddr");
        std::string adapter_name;
        if (gipa && probe_driver_adapter(gipa, &adapter_name, nullptr)) {
            g_vk_handle = h;
            if (!adapter_name.empty()) {
                std::snprintf(g_gpu_summary, sizeof(g_gpu_summary), "%s", adapter_name.c_str());
            }
            set_summary("Vulkan driver: Custom '" + label + "' (" + full_path +
                        ", adapter='" + (adapter_name.empty() ? detected_gpu : adapter_name) + "')");
            return g_vk_handle;
        }
        __android_log_print(ANDROID_LOG_WARN, "SUPERHOT",
            "[VK] custom driver '%s' loaded but adapter probe failed — falling back to System Vulkan",
            full_path.c_str());
        dlclose(h);
    } else {
        __android_log_print(ANDROID_LOG_WARN, "SUPERHOT",
            "[VK] failed to load custom driver '%s' — falling back to System Vulkan",
            full_path.c_str());
    }

    set_summary("Vulkan driver: System fallback (failed '" + label + "' at " + full_path +
                ", gpu='" + detected_gpu + "')");
    g_vk_handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    return g_vk_handle;
}
