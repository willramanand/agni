/*
 * Vulkan 1.3 Capability Probe for Rhift Android (A6-01 / QA-01)
 * Evaluates ALL mandatory Rhift Vulkan 1.3 features WITHOUT short-circuiting so every missing
 * capability is reported together in a single structured JSON document.
 *
 * Supports:
 * - Android NDK build (VK_KHR_android_surface)
 * - Desktop host Vulkan validation (when compiled without __ANDROID__)
 * - Synthetic capability self-test (--self-test) proving non-short-circuit missing feature report
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif

#if !defined(PROBE_SELF_TEST_ONLY)
#include <vulkan/vulkan.h>
#endif

typedef struct RhiftCapabilityInput {
    uint32_t loader_api_version;
    uint32_t device_api_version;
    uint32_t device_type; /* 1=integrated, 2=discrete, 3=virtual, 4=cpu */
    int has_khr_surface;
    int has_khr_android_surface;
    int has_khr_swapchain;
    int dynamic_rendering;
    int synchronization2;
    int timeline_semaphore;
    int shader_draw_parameters;
    int graphics_queue_family;
    int present_supported;
    char device_name[256];
} RhiftCapabilityInput;

static void append_missing(const char* missing[], int* count, int max_count, const char* name) {
    if (*count < max_count) {
        missing[*count] = name;
        (*count)++;
    }
}

static int evaluate_rhift_capabilities(const RhiftCapabilityInput* in, int emit_json) {
    const char* missing[16];
    int missing_count = 0;

    const uint32_t vk_1_3 = ((uint32_t)1u << 22) | ((uint32_t)3u << 12);
    if (in->loader_api_version < vk_1_3) {
        append_missing(missing, &missing_count, 16, "loader_vulkan_1_3");
    }
    if (in->device_api_version < vk_1_3) {
        append_missing(missing, &missing_count, 16, "device_vulkan_1_3");
    }
    if (!in->has_khr_surface) {
        append_missing(missing, &missing_count, 16, "VK_KHR_surface");
    }
    if (!in->has_khr_android_surface) {
        append_missing(missing, &missing_count, 16, "VK_KHR_android_surface");
    }
    if (!in->has_khr_swapchain) {
        append_missing(missing, &missing_count, 16, "VK_KHR_swapchain");
    }
    if (!in->dynamic_rendering) {
        append_missing(missing, &missing_count, 16, "dynamicRendering");
    }
    if (!in->synchronization2) {
        append_missing(missing, &missing_count, 16, "synchronization2");
    }
    if (!in->timeline_semaphore) {
        append_missing(missing, &missing_count, 16, "timelineSemaphore");
    }
    if (!in->shader_draw_parameters) {
        append_missing(missing, &missing_count, 16, "shaderDrawParameters");
    }
    if (in->graphics_queue_family < 0) {
        append_missing(missing, &missing_count, 16, "graphics_queue");
    }
    if (!in->present_supported) {
        append_missing(missing, &missing_count, 16, "surface_present_support");
    }

    int is_software = (in->device_type == 4u || in->device_type == 3u);
    int compatible = (missing_count == 0);

    if (emit_json) {
        printf("{\n");
        printf("  \"schema\": 1,\n");
        printf("  \"device_name\": \"%s\",\n", in->device_name);
        printf("  \"loader_api\": \"%u.%u.%u\",\n",
               (in->loader_api_version >> 22) & 0x7Fu,
               (in->loader_api_version >> 12) & 0x3FFu,
               in->loader_api_version & 0xFFFu);
        printf("  \"device_api\": \"%u.%u.%u\",\n",
               (in->device_api_version >> 22) & 0x7Fu,
               (in->device_api_version >> 12) & 0x3FFu,
               in->device_api_version & 0xFFFu);
        printf("  \"is_software_or_virtual\": %s,\n", is_software ? "true" : "false");
        printf("  \"compatible\": %s,\n", compatible ? "true" : "false");
        printf("  \"missing_features\": [");
        for (int i = 0; i < missing_count; ++i) {
            if (i > 0) {
                printf(", ");
            }
            printf("\"%s\"", missing[i]);
        }
        printf("],\n");
        printf("  \"missing_count\": %d\n", missing_count);
        printf("}\n");
    }
    return missing_count;
}

static int run_self_test(void) {
    /* Verify non-short-circuit behavior: ALL 11 mandatory checks missing must report 11 */
    RhiftCapabilityInput empty;
    memset(&empty, 0, sizeof(empty));
    empty.graphics_queue_family = -1;
    strncpy(empty.device_name, "SyntheticMissingAll", sizeof(empty.device_name) - 1);
    int missing_all = evaluate_rhift_capabilities(&empty, 0);

    /* Verify partial missing reports exact count (3: dynamicRendering, synchronization2, VK_KHR_android_surface) */
    RhiftCapabilityInput partial;
    memset(&partial, 0, sizeof(partial));
    partial.loader_api_version = ((uint32_t)1u << 22) | ((uint32_t)3u << 12);
    partial.device_api_version = ((uint32_t)1u << 22) | ((uint32_t)3u << 12);
    partial.device_type = 2u;
    partial.has_khr_surface = 1;
    partial.has_khr_android_surface = 0;
    partial.has_khr_swapchain = 1;
    partial.dynamic_rendering = 0;
    partial.synchronization2 = 0;
    partial.timeline_semaphore = 1;
    partial.shader_draw_parameters = 1;
    partial.graphics_queue_family = 0;
    partial.present_supported = 1;
    strncpy(partial.device_name, "SyntheticPartial3Missing", sizeof(partial.device_name) - 1);
    int missing_partial = evaluate_rhift_capabilities(&partial, 1);

    /* Verify complete device reports 0 missing */
    partial.has_khr_android_surface = 1;
    partial.dynamic_rendering = 1;
    partial.synchronization2 = 1;
    int missing_none = evaluate_rhift_capabilities(&partial, 0);

    int ok = (missing_all == 11 && missing_partial == 3 && missing_none == 0);
    return ok ? 0 : 1;
}

#if !defined(PROBE_SELF_TEST_ONLY)
static int has_ext(const VkExtensionProperties* exts, uint32_t count, const char* name) {
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(exts[i].extensionName, name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int run_live_probe(void) {
    RhiftCapabilityInput in;
    memset(&in, 0, sizeof(in));
    in.graphics_queue_family = -1;
    strncpy(in.device_name, "NoVulkanDevice", sizeof(in.device_name) - 1);

    uint32_t loader_ver = VK_API_VERSION_1_0;
    PFN_vkEnumerateInstanceVersion enum_ver =
        (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
    if (enum_ver != NULL) {
        enum_ver(&loader_ver);
    }
    in.loader_api_version = loader_ver;

    uint32_t iext_count = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &iext_count, NULL);
    VkExtensionProperties iexts[256];
    if (iext_count > 256) {
        iext_count = 256;
    }
    if (iext_count > 0) {
        vkEnumerateInstanceExtensionProperties(NULL, &iext_count, iexts);
    }
    in.has_khr_surface = has_ext(iexts, iext_count, VK_KHR_SURFACE_EXTENSION_NAME);
#if defined(__ANDROID__)
    in.has_khr_android_surface = has_ext(iexts, iext_count, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#else
    in.has_khr_android_surface = 0;
#endif

    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "agni-vulkan-probe";
    app.apiVersion = (loader_ver >= VK_API_VERSION_1_3) ? VK_API_VERSION_1_3 : VK_API_VERSION_1_0;

    VkInstanceCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ci, NULL, &instance) != VK_SUCCESS) {
        return evaluate_rhift_capabilities(&in, 1) == 0 ? 0 : 1;
    }

    uint32_t dev_count = 0;
    vkEnumeratePhysicalDevices(instance, &dev_count, NULL);
    VkPhysicalDevice devs[8];
    if (dev_count > 8) {
        dev_count = 8;
    }
    if (dev_count > 0 && vkEnumeratePhysicalDevices(instance, &dev_count, devs) == VK_SUCCESS) {
        VkPhysicalDevice pd = devs[0];
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(pd, &props);
        in.device_api_version = props.apiVersion;
        in.device_type = (uint32_t)props.deviceType;
        strncpy(in.device_name, props.deviceName, sizeof(in.device_name) - 1);

        uint32_t dext_count = 0;
        vkEnumerateDeviceExtensionProperties(pd, NULL, &dext_count, NULL);
        VkExtensionProperties dexts[512];
        if (dext_count > 512) {
            dext_count = 512;
        }
        if (dext_count > 0) {
            vkEnumerateDeviceExtensionProperties(pd, NULL, &dext_count, dexts);
        }
        in.has_khr_swapchain = has_ext(dexts, dext_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);

        VkPhysicalDeviceVulkan11Features f11;
        VkPhysicalDeviceVulkan12Features f12;
        VkPhysicalDeviceVulkan13Features f13;
        VkPhysicalDeviceFeatures2 f2;
        memset(&f11, 0, sizeof(f11));
        memset(&f12, 0, sizeof(f12));
        memset(&f13, 0, sizeof(f13));
        memset(&f2, 0, sizeof(f2));
        f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f2.pNext = &f13;
        f13.pNext = &f12;
        f12.pNext = &f11;
        vkGetPhysicalDeviceFeatures2(pd, &f2);
        in.dynamic_rendering = (int)f13.dynamicRendering;
        in.synchronization2 = (int)f13.synchronization2;
        in.timeline_semaphore = (int)f12.timelineSemaphore;
        in.shader_draw_parameters = (int)f11.shaderDrawParameters;

        uint32_t qcount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, NULL);
        VkQueueFamilyProperties qprops[16];
        if (qcount > 16) {
            qcount = 16;
        }
        if (qcount > 0) {
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, qprops);
            for (uint32_t q = 0; q < qcount; ++q) {
                if ((qprops[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
                    in.graphics_queue_family = (int)q;
                    break;
                }
            }
        }
        /* Surface present support requires a real ANativeWindow/VkSurfaceKHR; reported as unprobed here */
        in.present_supported = 0;
    }

    vkDestroyInstance(instance, NULL);
    return evaluate_rhift_capabilities(&in, 1) == 0 ? 0 : 1;
}
#endif

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--self-test") == 0) {
        return run_self_test();
    }
#if defined(PROBE_SELF_TEST_ONLY)
    return run_self_test();
#else
    return run_live_probe();
#endif
}
