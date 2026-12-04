// ngx-vk-linux: an NGX Vulkan DLL - HelixSR's helixsr.dll (HLX DLSS) - in a native Linux program.
//
// NVIDIA's NGX API for Vulkan as C calls: load the DLL with ngxvkLoad, then ngxvkInit, the parameter calls,
// ngxvkCreateFeature / ngxvkEvaluateFeature / ngxvkReleaseFeature, as an NGX program does on Windows. The names of the
// parameters ("Width", "Color", "DLSS.Feature.Create.Flags", ...) and the values of the results, features and flags are
// NGX's own (NVIDIA's DLSS SDK, nvsdk_ngx_defs.h); this header declares only what crosses the bridge. Vulkan handles
// and function pointers are the program's own, Linux ones: the library bridges them.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NGXVK_API __attribute__((visibility("default")))

typedef uint32_t NgxvkResult;                         // NVSDK_NGX_Result: 1 success, 0xBAD0xxxx a failure
#define NGXVK_SUCCESS 1u
#define NGXVK_FAILED(r) (((r) & 0xFFF00000u) == 0xBAD00000u)
typedef struct NgxvkParameter NgxvkParameter;         // NVSDK_NGX_Parameter (the DLL's object)
typedef struct NgxvkHandle NgxvkHandle;               // NVSDK_NGX_Handle (a feature)
#define NGXVK_FEATURE_SUPER_SAMPLING 1                // NVSDK_NGX_Feature_SuperSampling (DLSS)

// a Vulkan image (or buffer) for a parameter (SetVoidPointer "Color", "Output", ...): NVSDK_NGX_Resource_VK's layout
typedef struct NgxvkResourceVK {
    union {
        struct {
            VkImageView imageView;
            VkImage image;
            VkImageSubresourceRange subresourceRange;
            VkFormat format;
            uint32_t width;
            uint32_t height;
        } imageView;
        struct {
            VkBuffer buffer;
            uint32_t sizeInBytes;
        } buffer;
    } resource;
    uint32_t type;      // 0 an image view, 1 a buffer
    uint8_t readWrite;  // (bool) the image has VK_IMAGE_USAGE_STORAGE_BIT: an output is
} NgxvkResourceVK;

// loads the NGX DLL at `path` (helixsr.dll; the files beside it are its own): 0 done (or already), else nonzero -
// ngxvkError says why. One NGX DLL per process.
NGXVK_API int ngxvkLoad(const char* path);
NGXVK_API const char* ngxvkError(void);

// NVSDK_NGX_VULKAN_Init_Ext2: `dataPath` a folder the DLL may write its logs and caches to (UTF-8); the procedure
// address functions may be null (the DLL then reaches libvulkan itself)
NGXVK_API NgxvkResult ngxvkInit(unsigned long long applicationId, const char* dataPath, VkInstance instance,
                                VkPhysicalDevice physicalDevice, VkDevice device,
                                PFN_vkGetInstanceProcAddr getInstanceProcAddr, PFN_vkGetDeviceProcAddr getDeviceProcAddr);
NGXVK_API NgxvkResult ngxvkShutdown(VkDevice device);

// the parameter objects: the capability set (its callbacks included), or one of the program's own
NGXVK_API NgxvkResult ngxvkGetCapabilityParameters(NgxvkParameter** out);
NGXVK_API NgxvkResult ngxvkAllocateParameters(NgxvkParameter** out);
NGXVK_API NgxvkResult ngxvkDestroyParameters(NgxvkParameter* parameters);
NGXVK_API void ngxvkSetI(NgxvkParameter* p, const char* name, int value);
NGXVK_API void ngxvkSetUI(NgxvkParameter* p, const char* name, unsigned int value);
NGXVK_API void ngxvkSetF(NgxvkParameter* p, const char* name, float value);
NGXVK_API void ngxvkSetD(NgxvkParameter* p, const char* name, double value);
NGXVK_API void ngxvkSetULL(NgxvkParameter* p, const char* name, unsigned long long value);
NGXVK_API void ngxvkSetVoidPointer(NgxvkParameter* p, const char* name, void* value);
NGXVK_API NgxvkResult ngxvkGetI(NgxvkParameter* p, const char* name, int* value);
NGXVK_API NgxvkResult ngxvkGetUI(NgxvkParameter* p, const char* name, unsigned int* value);
NGXVK_API NgxvkResult ngxvkGetF(NgxvkParameter* p, const char* name, float* value);
NGXVK_API NgxvkResult ngxvkGetD(NgxvkParameter* p, const char* name, double* value);
NGXVK_API NgxvkResult ngxvkGetULL(NgxvkParameter* p, const char* name, unsigned long long* value);
NGXVK_API NgxvkResult ngxvkGetVoidPointer(NgxvkParameter* p, const char* name, void** value);
NGXVK_API void ngxvkReset(NgxvkParameter* p);
// calls the DLL's callback a parameter holds ("DLSSOptimalSettingsCallback", "DLSSGetStatsCallback") on `p`;
// NVSDK_NGX_Result_FAIL_OutOfDate when it holds none
NGXVK_API NgxvkResult ngxvkCallParameterCallback(NgxvkParameter* p, const char* name);

NGXVK_API NgxvkResult ngxvkGetScratchBufferSize(int feature, const NgxvkParameter* p, size_t* size);
// NVSDK_NGX_VULKAN_CreateFeature1 (the command buffer recording, as on Windows)
NGXVK_API NgxvkResult ngxvkCreateFeature(VkDevice device, VkCommandBuffer commandBuffer, int feature,
                                         NgxvkParameter* p, NgxvkHandle** out);
// NVSDK_NGX_VULKAN_EvaluateFeature_C, no progress callback
NGXVK_API NgxvkResult ngxvkEvaluateFeature(VkCommandBuffer commandBuffer, const NgxvkHandle* feature, const NgxvkParameter* p);
NGXVK_API NgxvkResult ngxvkReleaseFeature(NgxvkHandle* feature);

#ifdef __cplusplus
}
#endif
