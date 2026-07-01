/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * Copyright 2025 LunarG, Inc.
 * Copyright 2025 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "kk_device_memory.h"

#include "kk_device.h"
#include "kk_entrypoints.h"
#include "kk_physical_device.h"

#include "kosmickrisp/bridge/mtl_bridge.h"

#include "vulkan/vulkan_metal.h"

#include "util/os_misc.h"
#include "util/u_atomic.h"
#include "util/u_memory.h"

#include <inttypes.h>
#include <sys/mman.h>

#include <mach/mach_init.h>
#include <mach/mach_vm.h>
#include <mach/vm_map.h>

/* Supports mtlheap only */
const VkExternalMemoryProperties kk_mtlheap_mem_props = {
   .externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT |
                             VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
   .exportFromImportedHandleTypes =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT,
   .compatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT,
};

const VkExternalMemoryProperties kk_host_mem_props = {
   .externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
   .exportFromImportedHandleTypes = 0,
   .compatibleHandleTypes =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT |
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_MAPPED_FOREIGN_MEMORY_BIT_EXT,
};

#ifdef VK_USE_PLATFORM_METAL_EXT
VKAPI_ATTR VkResult VKAPI_CALL
kk_GetMemoryMetalHandlePropertiesEXT(
   VkDevice device, VkExternalMemoryHandleTypeFlagBits handleType,
   const void *pHandle,
   VkMemoryMetalHandlePropertiesEXT *pMemoryMetalHandleProperties)
{
   VK_FROM_HANDLE(kk_device, dev, device);
   struct kk_physical_device *pdev = kk_device_physical(dev);

   /* We only support heaps since that's the backing for all our memory and
    * simplifies implementation */
   switch (handleType) {
   case VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT:
      break;
   default:
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }
   pMemoryMetalHandleProperties->memoryTypeBits =
      BITFIELD_MASK(pdev->mem_type_count);

   return VK_SUCCESS;
}
#endif /* VK_USE_PLATFORM_METAL_EXT */

VKAPI_ATTR VkResult VKAPI_CALL
kk_GetMemoryHostPointerPropertiesEXT(
   VkDevice device, VkExternalMemoryHandleTypeFlagBits handleType,
   UNUSED const void *pHandle,
   VkMemoryHostPointerPropertiesEXT *pMemoryHostPointerProperties)
{
   VK_FROM_HANDLE(kk_device, dev, device);
   struct kk_physical_device *pdev = kk_device_physical(dev);

   switch (handleType) {
   case VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT:
   case VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_MAPPED_FOREIGN_MEMORY_BIT_EXT:
      break;
   default:
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }
   /* Imported host memory is backed by a no-copy MTLBuffer (no MTLHeAP), so
    * strictly only HOST_VISIBLE types make sense here. But CrossOver's wow64
    * winevulkan host-imports allocations regardless of their memory type and
    * treats a type excluded from this mask as an allocation failure, so
    * restricting the mask hangs the guest at swapchain setup. Keep all types
    * advertised — heap-requiring resources are already kept out of imported
    * memory by the image-side memoryTypeBits exclusion. */
   pMemoryHostPointerProperties->memoryTypeBits =
      BITFIELD_MASK(pdev->mem_type_count);

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *pAllocateInfo,
                  const VkAllocationCallbacks *pAllocator, VkDeviceMemory *pMem)
{
   VK_FROM_HANDLE(kk_device, dev, device);
   struct kk_device_memory *mem;
   VkResult result = VK_SUCCESS;
   const VkImportMemoryMetalHandleInfoEXT *metal_info = vk_find_struct_const(
      pAllocateInfo->pNext, IMPORT_MEMORY_METAL_HANDLE_INFO_EXT);
   const VkImportMemoryHostPointerInfoEXT *host_info = vk_find_struct_const(
      pAllocateInfo->pNext, IMPORT_MEMORY_HOST_POINTER_INFO_EXT);

   // TODO_KOSMICKRISP Do the actual memory allocation with alignment
   // requirements. For now, align to the host page size instead of a
   // hardcoded 4096 so we match the actual mapping granularity.
   uint64_t alignment = 4096;
   os_get_page_size(&alignment);

   const uint64_t aligned_size =
      align64(pAllocateInfo->allocationSize, alignment);

   mem = vk_device_memory_create(&dev->vk, pAllocateInfo, pAllocator,
                                 sizeof(*mem));
   if (!mem)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   bool import_metal = metal_info && metal_info->handleType;
   bool import_host = host_info && host_info->handleType;

   if (import_metal || import_host) {
      mem->bo = CALLOC_STRUCT(kk_bo);
      if (!mem->bo) {
         result = vk_errorf(&dev->vk.base, VK_ERROR_OUT_OF_DEVICE_MEMORY, "%m");
         goto fail_alloc;
      }

      if (import_metal) {
         /* We only support heaps since that's the backing for all our memory
          * and simplifies implementation */
         assert(metal_info->handleType ==
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT);
         mem->bo->mtl_handle = mtl_retain(metal_info->handle);
         mem->bo->map =
            mtl_new_buffer_with_length(mem->bo->mtl_handle, mem->vk.size, 0u);
         mem->bo->size_B = mtl_heap_get_size(mem->bo->mtl_handle);
         kk_device_add_heap_to_residency_set(dev, mem->bo->mtl_handle);
      } else if (import_host) {
         /* The imported host pointer becomes a no-copy buffer. Optimal images
          * are kept out of host-visible memory types (see image memory
          * requirements), so this memory only backs buffers and linear images,
          * which do not need a heap. */
         mem->bo->map = mtl_new_buffer_with_bytes_no_copy(
            dev->mtl_handle, host_info->pHostPointer, mem->vk.size);
         mem->bo->size_B = mtl_buffer_get_length(mem->bo->map);
         kk_device_add_buffer_to_residency_set(dev, mem->bo->map);
      }

      /* Metal rejects imports that violate its constraints (no-copy buffers
       * need page-aligned pointer and page-multiple length) by returning nil.
       * Fail the allocation instead of propagating a nil buffer into every
       * later gpu-address/contents query. */
      if (mem->bo->map == NULL) {
         FREE(mem->bo);
         mem->bo = NULL;
         result = vk_errorf(&dev->vk.base, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                            "failed to import external memory into Metal");
         goto fail_alloc;
      }

      mem->bo->gpu = mtl_buffer_get_gpu_address(mem->bo->map);
      mem->bo->cpu = mtl_get_contents(mem->bo->map);
   } else {
      result =
         kk_alloc_bo(dev, &dev->vk.base, aligned_size, alignment, &mem->bo);
      if (result != VK_SUCCESS)
         goto fail_alloc;
   }

   *pMem = kk_device_memory_to_handle(mem);

   return VK_SUCCESS;

fail_alloc:
   vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
kk_FreeMemory(VkDevice device, VkDeviceMemory _mem,
              const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(kk_device, dev, device);
   VK_FROM_HANDLE(kk_device_memory, mem, _mem);

   if (!mem)
      return;

   kk_destroy_bo(dev, mem->bo);

   vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_MapMemory2KHR(VkDevice device, const VkMemoryMapInfoKHR *pMemoryMapInfo,
                 void **ppData)
{
   VK_FROM_HANDLE(kk_device, dev, device);
   VK_FROM_HANDLE(kk_device_memory, mem, pMemoryMapInfo->memory);
   VkResult result = VK_SUCCESS;

   if (mem == NULL) {
      *ppData = NULL;
      return VK_SUCCESS;
   }

   const VkDeviceSize offset = pMemoryMapInfo->offset;
   const VkDeviceSize size = vk_device_memory_range(
      &mem->vk, pMemoryMapInfo->offset, pMemoryMapInfo->size);

   /* VK_EXT_map_memory_placed. wow64 winevulkan needs placed maps: without
    * them it falls back to VK_EXT_external_memory_host and eagerly imports
    * every mappable allocation into the 32-bit guest address space for the
    * allocation's whole lifetime, exhausting the guest's 4 GiB of address
    * space. */
   void *placed_addr = NULL;
   if (pMemoryMapInfo->flags & VK_MEMORY_MAP_PLACED_BIT_EXT) {
      const VkMemoryMapPlacedInfoEXT *placed_info = vk_find_struct_const(
         pMemoryMapInfo->pNext, MEMORY_MAP_PLACED_INFO_EXT);

      /* VUID-VkMemoryMapInfo-flags-09570 requires a placed info struct with
       * a non-NULL, minPlacedMemoryMapAlignment-aligned pPlacedAddress */
      assert(placed_info != NULL);
      placed_addr = placed_info->pPlacedAddress;
      assert(placed_addr != NULL);

      /* Since we do not support memoryMapRangePlaced, placed maps must cover
       * the whole allocation (VUID-VkMemoryMapInfo-flags-09573 requires
       * offset zero, VUID-VkMemoryMapInfo-flags-09574 requires size
       * VK_WHOLE_SIZE or the full allocation size). */
      assert(offset == 0);
      assert(pMemoryMapInfo->size == VK_WHOLE_SIZE ||
             pMemoryMapInfo->size == mem->vk.size);
   }

   /* From the Vulkan spec version 1.0.32 docs for MapMemory:
    *
    *  * If size is not equal to VK_WHOLE_SIZE, size must be greater than 0
    *    assert(size != 0);
    *  * If size is not equal to VK_WHOLE_SIZE, size must be less than or
    *    equal to the size of the memory minus offset
    */
   assert(size > 0);
   assert(offset + size <= mem->bo->size_B);

   if (size != (size_t)size) {
      return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                       "requested size 0x%" PRIx64 " does not fit in %u bits",
                       size, (unsigned)(sizeof(size_t) * 8));
   }

   /* From the Vulkan 1.2.194 spec:
    *
    *    "memory must not be currently host mapped"
    */
   if (mem->map != NULL) {
      return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                       "Memory object already mapped.");
   }

   if (placed_addr != NULL) {
      /* Only host-visible memory (storageModeShared, so MTLBuffer.contents
       * is available) can be mapped at all, let alone placed. */
      if (mem->bo->cpu == NULL) {
         return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                          "Placed map requested on memory without a CPU "
                          "mapping.");
      }

      uint64_t page_size = 4096;
      os_get_page_size(&page_size);

      /* MTLBuffer.contents is page-aligned host memory, so we can remap it
       * at page granularity. Do not silently corrupt neighbors if that ever
       * stops holding. */
      assert(((uintptr_t)mem->bo->cpu & (page_size - 1)) == 0);
      /* VUID-VkMemoryMapPlacedInfoEXT-pPlacedAddress-09577 */
      assert(((uintptr_t)placed_addr & (page_size - 1)) == 0);

      /* Alias the MTLBuffer's pages at the caller-requested address. The
       * whole allocation is remapped (memoryMapRangePlaced is false),
       * rounded up to host page size. copy=FALSE shares the physical pages,
       * so CPU writes through the placed address are the same shared-storage
       * bytes the GPU sees. */
      const mach_vm_size_t placed_size_B = align64(mem->vk.size, page_size);
      mach_vm_address_t target_addr = (mach_vm_address_t)(uintptr_t)placed_addr;
      vm_prot_t cur_prot, max_prot;
      kern_return_t ret = mach_vm_remap(
         mach_task_self(), &target_addr, placed_size_B, 0 /* mask */,
         VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
         (mach_vm_address_t)(uintptr_t)mem->bo->cpu, FALSE /* copy */,
         &cur_prot, &max_prot, VM_INHERIT_DEFAULT);
      if (ret != KERN_SUCCESS) {
         return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                          "mach_vm_remap to placed address %p failed: %d",
                          placed_addr, (int)ret);
      }
      assert(target_addr == (mach_vm_address_t)(uintptr_t)placed_addr);

      mem->map = placed_addr;
      mem->map_placed = true;
      mem->map_placed_size_B = placed_size_B;
   } else {
      mem->map = mem->bo->cpu;
   }

   *ppData = mem->map + offset;

   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_UnmapMemory2KHR(VkDevice device,
                   const VkMemoryUnmapInfoKHR *pMemoryUnmapInfo)
{
   VK_FROM_HANDLE(kk_device, dev, device);
   VK_FROM_HANDLE(kk_device_memory, mem, pMemoryUnmapInfo->memory);

   if (mem == NULL)
      return VK_SUCCESS;

   if (mem->map_placed) {
      mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)mem->map;

      if (pMemoryUnmapInfo->flags & VK_MEMORY_UNMAP_RESERVE_BIT_EXT) {
         /* Replace the placed mapping with an inaccessible anonymous
          * reservation so the caller keeps ownership of the address range
          * (winevulkan always unmaps with the reserve bit and expects to be
          * able to place a new mapping there later). */
         kern_return_t ret = mach_vm_map(
            mach_task_self(), &addr, mem->map_placed_size_B, 0 /* mask */,
            VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MEMORY_OBJECT_NULL,
            0 /* offset */, FALSE /* copy */, VM_PROT_NONE, VM_PROT_NONE,
            VM_INHERIT_DEFAULT);
         if (ret != KERN_SUCCESS) {
            return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                             "mach_vm_map over placed mapping %p failed: %d",
                             mem->map, (int)ret);
         }
      } else {
         mach_vm_deallocate(mach_task_self(), addr, mem->map_placed_size_B);
      }

      mem->map_placed = false;
      mem->map_placed_size_B = 0;
   }

   mem->map = NULL;

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_FlushMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount,
                           const VkMappedMemoryRange *pMemoryRanges)
{
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_InvalidateMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount,
                                const VkMappedMemoryRange *pMemoryRanges)
{
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
kk_GetDeviceMemoryCommitment(VkDevice device, VkDeviceMemory _mem,
                             VkDeviceSize *pCommittedMemoryInBytes)
{
   VK_FROM_HANDLE(kk_device_memory, mem, _mem);

   *pCommittedMemoryInBytes = mem->bo->size_B;
}

#ifdef VK_USE_PLATFORM_METAL_EXT
VKAPI_ATTR VkResult VKAPI_CALL
kk_GetMemoryMetalHandleEXT(
   VkDevice device, const VkMemoryGetMetalHandleInfoEXT *pGetMetalHandleInfo,
   void **pHandle)
{
   /* We only support heaps since that's the backing for all our memory and
    * simplifies implementation */
   assert(pGetMetalHandleInfo->handleType ==
          VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT);
   VK_FROM_HANDLE(kk_device_memory, mem, pGetMetalHandleInfo->memory);

   /* In some cases, such as host pointer imports, we don't have a MTLHeap */
   if (!mem->bo->mtl_handle)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   /* From the Vulkan spec of vkGetMemoryMetalHandleEXT:
    *
    *    "Unless the app retains the handle object returned by the call,
    *     the lifespan will be the same as the associated VkDeviceMemory"
    */
   *pHandle = mem->bo->mtl_handle;
   return VK_SUCCESS;
}
#endif /* VK_USE_PLATFORM_METAL_EXT */

VKAPI_ATTR uint64_t VKAPI_CALL
kk_GetDeviceMemoryOpaqueCaptureAddress(
   UNUSED VkDevice device, const VkDeviceMemoryOpaqueCaptureAddressInfo *pInfo)
{
   VK_FROM_HANDLE(kk_device_memory, mem, pInfo->memory);

   return mem->bo->gpu;
}
