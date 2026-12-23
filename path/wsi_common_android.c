#include "wsi_common.h"
#include "wsi_common_private.h"
#include "vk_log.h"
#include "../wrapper/wrapper_log.h"

#include <android/hardware_buffer.h>
#include <vndk/hardware_buffer.h>
#include <drm-uapi/drm_fourcc.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM 5

static enum wsi_swapchain_blit_type
wsi_get_ahardware_buffer_blit_type(const struct wsi_device *wsi,
                                   VkDevice device)
{
   AHardwareBuffer *ahardware_buffer;
   VkResult result;

   if (AHardwareBuffer_allocate(&(AHardwareBuffer_Desc){
      .width = 500,
      .height = 500,
      .layers = 1,
      .format = AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM,
      .usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
               AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
               AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
               AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN },
                                &ahardware_buffer) != 0) {
      WRAPPER_LOG(error, "Failed to allocate ahardware buffer, blitting");
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   }

   VkAndroidHardwareBufferFormatPropertiesANDROID ahardware_buffer_format_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
      .pNext = NULL,
   };
   VkAndroidHardwareBufferPropertiesANDROID ahardware_buffer_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
      .pNext = &ahardware_buffer_format_props,
   };
   result = wsi->GetAndroidHardwareBufferPropertiesANDROID(
      device, ahardware_buffer, &ahardware_buffer_props);

   AHardwareBuffer_release(ahardware_buffer);

   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to get ahardware buffer properties, blitting");
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   }

   VkPhysicalDeviceExternalImageFormatInfo external_format_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
      .pNext = NULL,
      .handleType =
         VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
   };
   VkPhysicalDeviceImageFormatInfo2 format_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
      .pNext = &external_format_info,
      .format = ahardware_buffer_format_props.format,
      .type = VK_IMAGE_TYPE_2D,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT,
      .flags = 0u,
   };
   VkExternalImageFormatProperties external_format_props = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
      .pNext = NULL,
   };
   VkImageFormatProperties2 format_props = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
      .pNext = &external_format_props,
   };
   result = wsi->GetPhysicalDeviceImageFormatProperties2(
      wsi->pdevice, &format_info, &format_props);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "External Image format not supported, blitting");
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   }

   if (!(external_format_props.externalMemoryProperties.externalMemoryFeatures
         & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
      WRAPPER_LOG(error, "External image format isn't importable, blitting");
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   }

   return WSI_SWAPCHAIN_NO_BLIT;
}

enum wsi_swapchain_blit_type
wsi_get_android_blit_type(const struct wsi_device *wsi,
                          const struct wsi_base_image_params *params,
                          VkDevice device)
{
   if (params->android_alias)
      return WSI_SWAPCHAIN_NO_BLIT;

   int wrapper_blit = getenv("WRAPPER_BLIT") && atoi(getenv("WRAPPER_BLIT"));
   if (wsi->needs_blit || wrapper_blit)
      return WSI_SWAPCHAIN_IMAGE_BLIT;

   return wsi_get_ahardware_buffer_blit_type(wsi, device);
}

static int
wsi_pick_ahb_dmabuf_fd(const native_handle_t *handle, off_t *out_size)
{
   int best_fd = -1;
   off_t best_size = 0;

   for (int i = 0; handle && i < handle->numFds; i++) {
      struct stat st;
      if (fstat(handle->data[i], &st) == 0 && st.st_size > best_size) {
         best_size = st.st_size;
         best_fd = handle->data[i];
      }
   }

   if (out_size)
      *out_size = best_size;
   return best_fd;
}

static VkResult
wsi_create_ahardware_buffer_alias_mem(const struct wsi_swapchain *chain,
                                      const struct wsi_image_info *info,
                                      struct wsi_image *image)
{
   const struct wsi_device *wsi = chain->wsi;
   VkImage old_image = image->image;
   VkResult result;

   const native_handle_t *handle = AHardwareBuffer_getNativeHandle(image->ahardware_buffer);
   AHardwareBuffer_Desc desc;
   AHardwareBuffer_describe(image->ahardware_buffer, &desc);

   off_t fd_size = 0;
   int fd = wsi_pick_ahb_dmabuf_fd(handle, &fd_size);
   if (fd < 0) {
      WRAPPER_LOG(error, "No dma-buf fd in ahardware buffer");
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   const uint64_t mod = DRM_FORMAT_MOD_LINEAR;
   const VkDeviceSize row_pitch = (VkDeviceSize)desc.stride * 4;
   const VkSubresourceLayout plane_layout = {
      .offset = 0,
      .rowPitch = row_pitch,
   };
   const VkImageDrmFormatModifierExplicitCreateInfoEXT modifier_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
      .drmFormatModifier = mod,
      .drmFormatModifierPlaneCount = 1,
      .pPlaneLayouts = &plane_layout,
   };
   const VkExternalMemoryImageCreateInfo external_memory_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .pNext = &modifier_info,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };
   VkImageCreateInfo image_info = info->create;
   image_info.pNext = &external_memory_info;
   image_info.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   image_info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;

   result = wsi->CreateImage(chain->device, &image_info,
                             &chain->alloc, &image->image);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to create alias image, res %d", result);
      return result;
   }
   wsi->DestroyImage(chain->device, old_image, &chain->alloc);

   VkMemoryRequirements reqs;
   wsi->GetImageMemoryRequirements(chain->device, image->image, &reqs);

   int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
   if (dup_fd < 0) {
      WRAPPER_LOG(error, "Failed to dup dma-buf fd");
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   const VkImportMemoryFdInfoKHR import_fd_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      .fd = dup_fd,
   };
   const VkMemoryDedicatedAllocateInfo dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .pNext = &import_fd_info,
      .image = image->image,
   };
   const VkDeviceSize alloc_size =
      fd_size > 0 ? MAX2((VkDeviceSize)fd_size, reqs.size) : reqs.size;
   const VkMemoryAllocateInfo memory_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &dedicated_info,
      .allocationSize = alloc_size,
      .memoryTypeIndex = wsi_select_device_memory_type(wsi, reqs.memoryTypeBits),
   };
   result = wsi->AllocateMemory(chain->device, &memory_info,
                                &chain->alloc, &image->memory);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to import alias image memory, res %d", result);
      close(dup_fd);
      return result;
   }

   image->num_planes = 1;
   image->row_pitches[0] = row_pitch;
   image->drm_modifier = mod;

   WRAPPER_LOG(info, "alias mem: %ux%u stride=%u pitch=%llu fd_size=%lld mod=0x%llx",
               desc.width, desc.height, desc.stride,
               (unsigned long long)row_pitch, (long long)fd_size,
               (unsigned long long)mod);

   return VK_SUCCESS;
}

static VkResult
wsi_create_ahardware_buffer_image_mem(const struct wsi_swapchain *chain,
                                      const struct wsi_image_info *info,
                                      struct wsi_image *image)
{
   const struct wsi_device *wsi = chain->wsi;
   VkImage old_image = image->image;
   VkResult result;

   WRAPPER_LOG(info, "Allocating memory for %dx%d image with format %d, usage %d, flags %d",
               info->create.extent.width, info->create.extent.height,
               info->create.format, info->create.usage,
               info->create.flags);

   VkAndroidHardwareBufferFormatPropertiesANDROID ahardware_buffer_format_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
      .pNext = NULL,
   };
   VkAndroidHardwareBufferPropertiesANDROID ahardware_buffer_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
      .pNext = &ahardware_buffer_format_props,
   };
   result = wsi->GetAndroidHardwareBufferPropertiesANDROID(
      chain->device, image->ahardware_buffer, &ahardware_buffer_props);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to get ahardware buffer properties, res %d", result);
      return result;
   }

   VkImageCreateInfo new_image_create_info = info->create;
   if (ahardware_buffer_format_props.externalFormat)
      new_image_create_info.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   new_image_create_info.format = ahardware_buffer_format_props.format;

   result = wsi->CreateImage(chain->device,
                             &new_image_create_info,
                             &chain->alloc, &image->image);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to create image, res %d", result);
      return result;
   }

   wsi->DestroyImage(chain->device, old_image, &chain->alloc);

   const VkMemoryDedicatedAllocateInfo memory_dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = image->image,
      .buffer = VK_NULL_HANDLE,
   };
   VkImportAndroidHardwareBufferInfoANDROID import_ahardware_buffer_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
      .pNext = &memory_dedicated_info,
      .buffer = image->ahardware_buffer,
   };
   VkMemoryAllocateInfo memory_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import_ahardware_buffer_info,
      .allocationSize = ahardware_buffer_props.allocationSize,
      .memoryTypeIndex =
         wsi_select_device_memory_type(wsi, ahardware_buffer_props.memoryTypeBits),
   };

   result = wsi->AllocateMemory(chain->device, &memory_info,
                                &chain->alloc, &image->memory);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to allocate image memory, res %d", result);
      return result;
   }

   AHardwareBuffer_Desc desc;
   AHardwareBuffer_describe(image->ahardware_buffer, &desc);

   image->num_planes = 1;
   image->row_pitches[0] = (VkDeviceSize)desc.stride * 4;
   image->drm_modifier = DRM_FORMAT_MOD_LINEAR;

   WRAPPER_LOG(info, "ahb mem: %ux%u stride=%u mod=0x%llx",
               desc.width, desc.height, desc.stride,
               (unsigned long long)image->drm_modifier);

   return VK_SUCCESS;
}

static VkResult
wsi_create_ahardware_buffer_blit_context(const struct wsi_swapchain *chain,
                                         const struct wsi_image_info *info,
                                         struct wsi_image *image)
{
   assert(chain->blit.type == WSI_SWAPCHAIN_IMAGE_BLIT);
   const struct wsi_device *wsi = chain->wsi;
   VkResult result;

   WRAPPER_LOG(info, "Creating blit context for %dx%d image with format %d, usage %d, flags %d",
               info->create.extent.width, info->create.extent.height,
               info->create.format, info->create.usage,
               info->create.flags);

   const VkExternalMemoryHandleTypeFlags handle_types =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

   VkAndroidHardwareBufferFormatPropertiesANDROID ahardware_buffer_format_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
      .pNext = NULL,
   };
   VkAndroidHardwareBufferPropertiesANDROID ahardware_buffer_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
      .pNext = &ahardware_buffer_format_props,
   };
   result = wsi->GetAndroidHardwareBufferPropertiesANDROID(
      chain->device, image->ahardware_buffer, &ahardware_buffer_props);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to get ahardware buffer properties, res %d", result);
      return result;
   }

   const VkExternalMemoryImageCreateInfo external_memory_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .handleTypes = handle_types,
   };
   const VkImageCreateInfo image_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = &external_memory_info,
      .flags = 0u,
      .extent = info->create.extent,
      .format = ahardware_buffer_format_props.format,
      .imageType = VK_IMAGE_TYPE_2D,
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_LINEAR,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .queueFamilyIndexCount = info->create.queueFamilyIndexCount,
      .pQueueFamilyIndices = info->create.pQueueFamilyIndices,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   result = wsi->CreateImage(chain->device, &image_info,
                             &chain->alloc, &image->blit.image);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to create blit image, res %d", result);
      return result;
   }

   VkMemoryDedicatedAllocateInfo blit_mem_dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .pNext = NULL,
      .image = image->blit.image,
      .buffer = VK_NULL_HANDLE,
   };
   VkImportAndroidHardwareBufferInfoANDROID import_ahardware_buffer_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
      .pNext = &blit_mem_dedicated_info,
      .buffer = image->ahardware_buffer,
   };
   VkMemoryAllocateInfo blit_mem_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import_ahardware_buffer_info,
      .allocationSize = ahardware_buffer_props.allocationSize,
      .memoryTypeIndex =
         wsi_select_device_memory_type(wsi, ahardware_buffer_props.memoryTypeBits),
   };

   result = wsi->AllocateMemory(chain->device, &blit_mem_info,
                                &chain->alloc, &image->blit.memory);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to allocate blit memory, res %d", result);
      return result;
   }

   result = wsi->BindImageMemory(chain->device, image->blit.image,
                                 image->blit.memory, 0);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to bind image memory, res %d", result);
      return result;
   }

   VkMemoryRequirements reqs;
   wsi->GetImageMemoryRequirements(chain->device, image->image, &reqs);

   const VkMemoryDedicatedAllocateInfo memory_dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = image->image,
   };
   const VkMemoryAllocateInfo memory_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &memory_dedicated_info,
      .allocationSize = reqs.size,
      .memoryTypeIndex =
         wsi_select_device_memory_type(wsi, reqs.memoryTypeBits),
   };

   result = wsi->AllocateMemory(chain->device, &memory_info,
                                &chain->alloc, &image->memory);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to allocate image memory, res %d", result);
      return result;
   }

   AHardwareBuffer_Desc desc;
   AHardwareBuffer_describe(image->ahardware_buffer, &desc);

   image->num_planes = 1;
   image->row_pitches[0] = (VkDeviceSize)desc.stride * 4;
   image->drm_modifier = DRM_FORMAT_MOD_LINEAR;

   return VK_SUCCESS;
}

inline static uint32_t
to_ahardware_buffer_format(VkFormat format) {
   switch (format) {
   case VK_FORMAT_B8G8R8A8_SRGB:
   case VK_FORMAT_B8G8R8A8_UNORM:
      return AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM;
   case VK_FORMAT_R5G6B5_UNORM_PACK16:
      return AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM;
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      return AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
   default:
      unreachable("unsupported format");
   }
}

static VkResult
wsi_configure_ahardware_buffer_image(const struct wsi_swapchain *chain,
                                     const VkSwapchainCreateInfoKHR *pCreateInfo,
                                     const bool blit,
                                     const bool alias,
                                     const bool gpu_only,
                                     struct wsi_image_info *info)
{
   VkResult result;

   VkExternalMemoryHandleTypeFlags handle_type =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

   result = wsi_configure_image(chain, pCreateInfo,
                                blit || alias ? 0 : handle_type, info);
   if (result != VK_SUCCESS)
      return result;

   info->ahardware_buffer_desc = vk_zalloc(&chain->alloc,
      sizeof(AHardwareBuffer_Desc), 8, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!info->ahardware_buffer_desc) {
      wsi_destroy_image_info(chain, info);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   *info->ahardware_buffer_desc = (AHardwareBuffer_Desc) {
      .width = pCreateInfo->imageExtent.width,
      .height = pCreateInfo->imageExtent.height,
      .layers = pCreateInfo->imageArrayLayers,
      .format = blit || alias
         ? AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM
         : to_ahardware_buffer_format(info->create.format),
      .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
               AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
               (alias || gpu_only ? 0 :
                        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                        AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN),
   };

   return VK_SUCCESS;
}

VkResult
wsi_configure_android_image(
   const struct wsi_swapchain *chain,
   const VkSwapchainCreateInfoKHR *pCreateInfo,
   const struct wsi_base_image_params *params,
   struct wsi_image_info *info)
{
   assert(params->image_type == WSI_IMAGE_TYPE_ANDROID);
   assert(chain->blit.type == WSI_SWAPCHAIN_NO_BLIT ||
          chain->blit.type == WSI_SWAPCHAIN_IMAGE_BLIT);

   VkResult result;

   const bool blit = chain->blit.type == WSI_SWAPCHAIN_IMAGE_BLIT;

   if ((result = wsi_configure_ahardware_buffer_image(chain, pCreateInfo, blit, params->android_alias, params->android_gpu_only, info)) != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to configure ahardware buffer image, res %d", result);
      return result;
   }

   if (params->android_alias) {
      info->create_mem = wsi_create_ahardware_buffer_alias_mem;
   } else if (blit) {
      wsi_configure_image_blit_image(chain, info);
      info->create_mem = wsi_create_ahardware_buffer_blit_context;
   } else {
      info->create_mem = wsi_create_ahardware_buffer_image_mem;
   }

   return VK_SUCCESS;
}
