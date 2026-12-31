#pragma once
// THE GAME'S CONSTANT BUFFERS IN THE VULKAN HOST (feature/vulkan, 2026-12-30; user: "AER: motion vectors per eye ... Port this"). In DX11
// the AER constant fixes (aerconst.cpp: motion vectors per eye, TAA ignores motion vectors, bent-normal history off) rewrite the game's
// constant data as it is uploaded (suntiles.cpp's UpdateSubresource / Map hooks -> aerconst::OnUpload). GRB_vulkan.exe has no upload call:
// its render backend writes each constant block into persistently mapped (host-visible) ring memory, then points a UNIFORM_BUFFER
// descriptor at it with vkUpdateDescriptorSets (vk+2BCDC3; four sets bound per draw / dispatch with vkCmdBindDescriptorSets vk+2BCEEC, no
// dynamic offsets). So: buffer -> memory + offset (vkBindBufferMemory), memory -> mapped pointer (vkMapMemory), and at each descriptor
// write of a uniform buffer whose range is a size aerconst watches (cb_g_Pass 1312 -- the same member offsets as DX11, checked in the
// container's SPIR-V -- the frame 2128, TAA 192, bent-normal 320 constants), the block's CPU address is handed to aerconst::OnUpload, once
// per frame and address (the same block is referenced by many draws' descriptors). The GPU reads it at execution, after the submit; a
// non-coherent memory type gets a flush of the patched range. Data reads / writes of the game's own constant memory only.

#include "vkshared.h"

namespace bpvr::vkconst {

void SetRealFns(PFN_vkFlushMappedMemoryRanges flush);
// vkcore.cpp's detours (after the real call succeeded)
void NoteAllocate(VkDeviceMemory memory, const VkMemoryAllocateInfo* info);
void NoteFree(VkDeviceMemory memory);
void NoteMap(VkDeviceMemory memory, VkDeviceSize offset, void* data);
void NoteUnmap(VkDeviceMemory memory);
void NoteBindBuffer(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset);
void NoteDestroyBuffer(VkBuffer buffer);
// vkcore.cpp's vkUpdateDescriptorSets detour, BEFORE the real call (any recording thread).
void OnUpdateDescriptorSets(VkDevice device, uint32_t writeCount, const VkWriteDescriptorSet* writes);
// THE RESOLVER, SHARED (2026-12-30, HUD PER EYE IN THE VULKAN HOST: vkhudeye.cpp's soft masks find the Phoenix mask rows the same way;
// factored out of OnUpdateDescriptorSets, unchanged). Bytes [offset, offset + range) of a buffer in mapped memory: their CPU address,
// the memory, the offset in it and its memory type. False = not in mapped memory (the buffer, its memory or the mapping unknown, or the
// range outside the mapping). Any thread (a shared lock).
bool Resolve(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize range, uint8_t** cpu, VkDeviceMemory* memory, VkDeviceSize* memOffset,
             uint32_t* type);
// After the CPU wrote [memOffset, memOffset + range) of memory: flushed when its type isn't host-coherent (widened to 256-byte atoms, to
// the allocation's end at most); nothing for a coherent one. 0 none needed, 1 flushed, -1 the flush failed. Any thread.
int FlushIfNonCoherent(VkDevice device, VkDeviceMemory memory, uint32_t type, VkDeviceSize memOffset, VkDeviceSize range);
// The present thread, once a frame: the frame boundary (a block's address is handed on once per frame) and the 10 s line.
void Frame();

} // namespace bpvr::vkconst
