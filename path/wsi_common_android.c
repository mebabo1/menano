#include "wsi_common.h"
#include "wsi_common_private.h"
#include "vk_log.h"
#include "../wrapper/wrapper_log.h"

#include <android/hardware_buffer.h>
#include <vndk/hardware_buffer.h>
#include <drm-uapi/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM
#define AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM 5
#endif

static bool
wsi_env_flag(const char *name)
{
   const char *v = getenv(name);
   return v && (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0);
}

static uint32_t
wsi_ahb_bytes_per_pixel(uint32_t ahb_format)
{
   switch (ahb_format) {
   case AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM:
      return 2;
   case AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM:
   case AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM:
   case AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM:
   case AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM:
      return 4;
   default:
      return 4;
   }
}

static VkResult
wsi_query_ahb_props(const struct wsi_device *wsi,
                      VkDevice device,
                      AHardwareBuffer *ahb,
                      VkAndroidHardwareBufferFormatPropertiesANDROID *fmt_props,
                      VkAndroidHardwareBufferPropertiesANDROID *props)
{
   *fmt_props = (VkAndroidHardwareBufferFormatPropertiesANDROID){
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
   };
   *props = (VkAndroidHardwareBufferPropertiesANDROID){
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
      .pNext = fmt_props,
   };
   return wsi->GetAndroidHardwareBufferPropertiesANDROID(device, ahb, props);
}

static enum wsi_swapchain_blit_type
wsi_get_ahardware_buffer_blit_type(const struct wsi_device *wsi,
                                   VkDevice device,
                                   uint32_t ahb_format)
{
   AHardwareBuffer *ahardware_buffer = NULL;
   VkResult result;

   if (AHardwareBuffer_allocate(&(AHardwareBuffer_Desc){
      .width = 500,
      .height = 500,
      .layers = 1,
      .format = ahb_format,
      .usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
               AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
               AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
               AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN },
                                &ahardware_buffer) != 0) {
      WRAPPER_LOG(error, "Failed to allocate ahardware buffer, blitting");
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   }

   VkAndroidHardwareBufferFormatPropertiesANDROID fmt_props;
   VkAndroidHardwareBufferPropertiesANDROID props;
   result = wsi_query_ahb_props(wsi, device, ahardware_buffer, &fmt_props, &props);
   AHardwareBuffer_release(ahardware_buffer);

   if (result != VK_SUCCESS || fmt_props.format == VK_FORMAT_UNDEFINED) {
      WRAPPER_LOG(error, "Failed to get valid ahardware buffer properties, blitting");
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   }

   VkPhysicalDeviceExternalImageFormatInfo ext_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
      .handleType =
         VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
   };
   VkPhysicalDeviceImageFormatInfo2 fmt_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
      .pNext = &ext_info,
      .format = fmt_props.format,
      .type = VK_IMAGE_TYPE_2D,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT,
   };
   VkExternalImageFormatProperties ext_props = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
   };
   VkImageFormatProperties2 img_props = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
      .pNext = &ext_props,
   };
   result = wsi->GetPhysicalDeviceImageFormatProperties2(
      wsi->pdevice, &fmt_info, &img_props);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "External Image format not supported, blitting");
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   }

   if (!(ext_props.externalMemoryProperties.externalMemoryFeatures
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
   if (wsi_env_flag("WRAPPER_BLIT") || wsi->needs_blit)
      return WSI_SWAPCHAIN_IMAGE_BLIT;

   if (params->android_alias &&
       !wsi_env_flag("WRAPPER_DISABLE_ALIAS") &&
       wsi_env_flag("WRAPPER_ENABLE_ALIAS")) {
      if (wsi_env_flag("WRAPPER_ALIAS_ALLOW_UNPROBED") &&
          !wsi_env_flag("WRAPPER_STRICT_ALIAS_PROBE")) {
         return WSI_SWAPCHAIN_NO_BLIT;
      }
      return wsi_get_ahardware_buffer_blit_type(
         wsi, device, AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM);
   }

   return wsi_get_ahardware_buffer_blit_type(
      wsi, device, AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM);
}

static int
wsi_pick_ahb_dmabuf_fd(const native_handle_t *handle,
                       off_t *out_size,
                       int *out_num_fds)
{
   int best_fd = -1;
   off_t best_size = 0;

   if (!handle || handle->numFds <= 0) {
      if (out_num_fds)
         *out_num_fds = 0;
      return -1;
   }

   if (out_num_fds)
      *out_num_fds = handle->numFds;

   for (int i = 0; i < handle->numFds; i++) {
      struct stat st;
      if (fstat(handle->data[i], &st) == 0) {
         WRAPPER_LOG(debug, "ahb fd[%d]=%d size=%lld mode=0%o rdev=%llu",
                     i, handle->data[i], (long long)st.st_size,
                     st.st_mode, (unsigned long long)st.st_rdev);
         if (best_fd < 0 || st.st_size > best_size) {
            best_size = st.st_size;
            best_fd = handle->data[i];
         }
      } else if (best_fd < 0) {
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
   VkImage new_image = VK_NULL_HANDLE;
   VkResult result;

   const native_handle_t *handle =
      AHardwareBuffer_getNativeHandle(image->ahardware_buffer);
   AHardwareBuffer_Desc desc;
   AHardwareBuffer_describe(image->ahardware_buffer, &desc);

   off_t fd_size = 0;
   int num_fds = 0;
   int fd = wsi_pick_ahb_dmabuf_fd(handle, &fd_size, &num_fds);
   if (fd < 0) {
      WRAPPER_LOG(error, "No dma-buf fd in ahardware buffer");
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   VkAndroidHardwareBufferFormatPropertiesANDROID fmt_props;
   VkAndroidHardwareBufferPropertiesANDROID ahb_props;
   VkResult props_res = wsi_query_ahb_props(
      wsi, chain->device, image->ahardware_buffer, &fmt_props, &ahb_props);

   const uint32_t bpp = wsi_ahb_bytes_per_pixel(desc.format);
   const VkDeviceSize row_pitch = (VkDeviceSize)desc.stride * bpp;
   const VkDeviceSize expected_min_bytes = row_pitch * (VkDeviceSize)desc.height;
   const bool use_explicit_linear =
      wsi_env_flag("WRAPPER_FORCE_ALIAS_LINEAR") ||
      wsi_env_flag("WRAPPER_FORCE_LINEAR");

   VkImageCreateInfo image_info = info->create;
   image_info.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   if (props_res == VK_SUCCESS && fmt_props.format != VK_FORMAT_UNDEFINED)
      image_info.format = fmt_props.format;

   uint64_t mod = DRM_FORMAT_MOD_INVALID;
   VkSubresourceLayout plane_layout = {
      .offset = 0,
      .rowPitch = row_pitch,
   };
   VkImageDrmFormatModifierExplicitCreateInfoEXT modifier_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
      .drmFormatModifier = DRM_FORMAT_MOD_LINEAR,
      .drmFormatModifierPlaneCount = 1,
      .pPlaneLayouts = &plane_layout,
   };
   VkExternalMemoryImageCreateInfo external_memory_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };

   if (use_explicit_linear) {
      mod = DRM_FORMAT_MOD_LINEAR;
      external_memory_info.pNext = &modifier_info;
      image_info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
   } else {
      image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
   }
   image_info.pNext = &external_memory_info;

   result = wsi->CreateImage(chain->device, &image_info,
                             &chain->alloc, &new_image);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to create alias image, res %d", result);
      return result;
   }

   VkMemoryRequirements reqs;
   wsi->GetImageMemoryRequirements(chain->device, new_image, &reqs);

   int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
   if (dup_fd < 0) {
      WRAPPER_LOG(error, "Failed to dup dma-buf fd: errno=%d", errno);
      wsi->DestroyImage(chain->device, new_image, &chain->alloc);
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
      .image = new_image,
   };

   VkDeviceSize alloc_size = reqs.size;
   if (fd_size > 0 && (VkDeviceSize)fd_size > alloc_size)
      alloc_size = (VkDeviceSize)fd_size;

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
      wsi->DestroyImage(chain->device, new_image, &chain->alloc);
      return result;
   }

   if (wsi->BindImageMemory) {
      result = wsi->BindImageMemory(chain->device, new_image, image->memory, 0);
      if (result != VK_SUCCESS) {
         WRAPPER_LOG(error, "Failed to bind alias image memory, res %d", result);
         wsi->FreeMemory(chain->device, image->memory, &chain->alloc);
         image->memory = VK_NULL_HANDLE;
         wsi->DestroyImage(chain->device, new_image, &chain->alloc);
         return result;
      }
   }

   image->image = new_image;
   if (old_image != VK_NULL_HANDLE)
      wsi->DestroyImage(chain->device, old_image, &chain->alloc);

   image->num_planes = 1;
   image->row_pitches[0] = row_pitch;
   image->drm_modifier = mod;

   if (fd_size > 0 && (VkDeviceSize)fd_size < expected_min_bytes) {
      WRAPPER_LOG(error,
                  "alias pitch mismatch: fd_size=%lld < min_bytes=%llu (stride=%u bpp=%u h=%u)",
                  (long long)fd_size, (unsigned long long)expected_min_bytes,
                  desc.stride, bpp, desc.height);
   }

   WRAPPER_LOG(debug,
               "alias mem: %ux%u num_fds=%d fd=%d dup_fd=%d fmt=%u vk_fmt=%d "
               "tiling=%d usage=0x%x stride=%u bpp=%u pitch=%llu "
               "min_bytes=%llu req_size=%llu fd_size=%lld mod=0x%llx",
               desc.width, desc.height, num_fds, fd, dup_fd, desc.format,
               (int)image_info.format, (int)image_info.tiling, desc.usage,
               desc.stride, bpp, (unsigned long long)row_pitch,
               (unsigned long long)expected_min_bytes,
               (unsigned long long)reqs.size, (long long)fd_size,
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

   VkAndroidHardwareBufferFormatPropertiesANDROID fmt_props;
   VkAndroidHardwareBufferPropertiesANDROID props;
   result = wsi_query_ahb_props(
      wsi, chain->device, image->ahardware_buffer, &fmt_props, &props);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to get ahardware buffer properties, res %d", result);
      return result;
   }

   VkImageCreateInfo new_info = info->create;
   if (fmt_props.externalFormat)
      new_info.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   if (fmt_props.format != VK_FORMAT_UNDEFINED)
      new_info.format = fmt_props.format;

   result = wsi->CreateImage(chain->device, &new_info,
                             &chain->alloc, &image->image);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to create image, res %d", result);
      return result;
   }
   wsi->DestroyImage(chain->device, old_image, &chain->alloc);

   const VkMemoryDedicatedAllocateInfo ded_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = image->image,
      .buffer = VK_NULL_HANDLE,
   };
   VkImportAndroidHardwareBufferInfoANDROID import_ahb = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
      .pNext = &ded_info,
      .buffer = image->ahardware_buffer,
   };
   VkMemoryAllocateInfo mem_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import_ahb,
      .allocationSize = props.allocationSize,
      .memoryTypeIndex =
         wsi_select_device_memory_type(wsi, props.memoryTypeBits),
   };

   result = wsi->AllocateMemory(chain->device, &mem_info,
                                &chain->alloc, &image->memory);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to allocate image memory, res %d", result);
      return result;
   }

   AHardwareBuffer_Desc desc;
   AHardwareBuffer_describe(image->ahardware_buffer, &desc);
   const uint32_t bpp = wsi_ahb_bytes_per_pixel(desc.format);

   image->num_planes = 1;
   image->row_pitches[0] = (VkDeviceSize)desc.stride * bpp;
   image->drm_modifier = DRM_FORMAT_MOD_INVALID;

   WRAPPER_LOG(debug, "ahb mem: %ux%u stride=%u bpp=%u mod=0x%llx",
               desc.width, desc.height, desc.stride, bpp,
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

   VkAndroidHardwareBufferFormatPropertiesANDROID fmt_props;
   VkAndroidHardwareBufferPropertiesANDROID props;
   result = wsi_query_ahb_props(
      wsi, chain->device, image->ahardware_buffer, &fmt_props, &props);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to get ahardware buffer properties, res %d", result);
      return result;
   }

   const VkExternalMemoryImageCreateInfo ext_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .handleTypes =
         VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
   };
   const VkImageCreateInfo blit_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = &ext_info,
      .extent = info->create.extent,
      .format = fmt_props.format != VK_FORMAT_UNDEFINED
         ? fmt_props.format
         : info->create.format,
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
   result = wsi->CreateImage(chain->device, &blit_info,
                             &chain->alloc, &image->blit.image);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to create blit image, res %d", result);
      return result;
   }

   VkMemoryDedicatedAllocateInfo blit_ded = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = image->blit.image,
      .buffer = VK_NULL_HANDLE,
   };
   VkImportAndroidHardwareBufferInfoANDROID import_ahb = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
      .pNext = &blit_ded,
      .buffer = image->ahardware_buffer,
   };
   VkMemoryAllocateInfo blit_mem_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import_ahb,
      .allocationSize = props.allocationSize,
      .memoryTypeIndex =
         wsi_select_device_memory_type(wsi, props.memoryTypeBits),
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

   if (image->memory == VK_NULL_HANDLE) {
      VkMemoryRequirements reqs;
      wsi->GetImageMemoryRequirements(chain->device, image->image, &reqs);

      const VkMemoryDedicatedAllocateInfo img_ded = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
         .image = image->image,
      };
      const VkMemoryAllocateInfo img_mem_info = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .pNext = &img_ded,
         .allocationSize = reqs.size,
         .memoryTypeIndex =
            wsi_select_device_memory_type(wsi, reqs.memoryTypeBits),
      };
      result = wsi->AllocateMemory(chain->device, &img_mem_info,
                                   &chain->alloc, &image->memory);
      if (result != VK_SUCCESS) {
         WRAPPER_LOG(error, "Failed to allocate image memory, res %d", result);
         return result;
      }
   }

   AHardwareBuffer_Desc desc;
   AHardwareBuffer_describe(image->ahardware_buffer, &desc);
   const uint32_t bpp = wsi_ahb_bytes_per_pixel(desc.format);

   image->num_planes = 1;
   image->row_pitches[0] = (VkDeviceSize)desc.stride * bpp;
   image->drm_modifier = DRM_FORMAT_MOD_INVALID;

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
      .format = to_ahardware_buffer_format(info->create.format),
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
   const bool disable_alias = wsi_env_flag("WRAPPER_DISABLE_ALIAS");
   const bool use_alias = params->android_alias && !disable_alias;

   WRAPPER_LOG(debug,
               "configure android image: %ux%u vk_fmt=%d blit=%d alias=%d(req=%d,dis=%d) gpu_only=%d",
               pCreateInfo->imageExtent.width,
               pCreateInfo->imageExtent.height,
               (int)pCreateInfo->imageFormat,
               blit, use_alias, params->android_alias, disable_alias,
               params->android_gpu_only);

   result = wsi_configure_ahardware_buffer_image(
      chain, pCreateInfo, blit, use_alias,
      params->android_gpu_only, info);
   if (result != VK_SUCCESS) {
      WRAPPER_LOG(error, "Failed to configure ahardware buffer image, res %d", result);
      return result;
   }

   if (use_alias) {
      info->create_mem = wsi_create_ahardware_buffer_alias_mem;
   } else if (blit) {
      wsi_configure_image_blit_image(chain, info);
      info->create_mem = wsi_create_ahardware_buffer_blit_context;
   } else {
      info->create_mem = wsi_create_ahardware_buffer_image_mem;
   }

   return VK_SUCCESS;
}
