# Vulkan headers

The Khronos Group's Vulkan API headers (`include/vulkan/*.h`, `include/vk_video/*.h`), header version 341, copied unchanged from
a local Vulkan SDK distribution (the copy shipped in Unreal Engine's `Engine/Source/ThirdParty/Vulkan/Include`) on 2026-12-30 for the
Vulkan port of the mod (branch `feature/vulkan`). Copyright 2015-2026 The Khronos Group Inc., SPDX-License-Identifier: Apache-2.0
(see the header of each file). Only the C headers are kept; nothing is linked -- the mod loads the system's `vulkan-1.dll` and resolves
every function at run time.
