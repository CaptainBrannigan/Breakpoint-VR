// nvgcuttest (2026-12-31): NVG LENS CUT IN THE VULKAN HOST -- the DLL's own GPU code checked offline on a standalone Vulkan device (the
// nvgtest model). usage: nvgcuttest <vs.spv> <ps_early.spv>   (DXC -spirv test shaders from build_nvgcuttest.ps1)
//  1. SlotsCS (src\dll\vknvgcut_cs_spv.h) with vknvgcut.cpp's descriptor layout (two R32_UINT storage texel buffers + a storage buffer, 32
//     bytes of push constants) on a 300-slot args buffer, stride 5 and stride 8 / phase 3: every slot against a CPU model -- goggle parts
//     moved into the mirror and zeroed in the game's, culled / others emptied in the mirror, the same recording again idempotent (its
//     stamps), another recording emptying the moved ones, the moved counter.
//  2. GatherCS: a list of slots copied into a readback.
//  3. The goggles' kill twins (vknvgcut_spv.h GoggleKill): a material-like fragment shader with [earlydepthstencil] and an OpPhi, drawn
//     with a depth test / write into RGBA8 + D32; and a depth-only pipeline given the generated kill shader, drawn into D32 alone. Inside
//     the circle neither colour nor depth may be written; outside both are -- every pixel against the CPU's test.
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <vector>

#include "vknvgcut_cs_spv.h"
#include "vknvgcut_spv.h"

using namespace bpvr::vknvgcut::spv;

static std::vector<uint32_t> Load(const char* path)
{
    std::ifstream f(path, std::ios::binary);
    std::vector<char> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> w(b.size() / 4);
    if (!w.empty())
        memcpy(w.data(), b.data(), w.size() * 4);
    return w;
}

#define VKF(name) static PFN_##name name = nullptr;
VKF(vkGetInstanceProcAddr) VKF(vkCreateInstance) VKF(vkEnumeratePhysicalDevices) VKF(vkGetPhysicalDeviceProperties) VKF(vkCreateDevice)
VKF(vkGetDeviceProcAddr) VKF(vkGetPhysicalDeviceMemoryProperties) VKF(vkGetDeviceQueue) VKF(vkCreateCommandPool) VKF(vkAllocateCommandBuffers)
VKF(vkBeginCommandBuffer) VKF(vkEndCommandBuffer) VKF(vkCreateImage) VKF(vkGetImageMemoryRequirements) VKF(vkAllocateMemory)
VKF(vkBindImageMemory) VKF(vkCreateImageView) VKF(vkCreateRenderPass) VKF(vkCreateFramebuffer) VKF(vkCreateShaderModule)
VKF(vkCreatePipelineLayout) VKF(vkCreateDescriptorSetLayout) VKF(vkCreateGraphicsPipelines) VKF(vkCreateComputePipelines)
VKF(vkCmdBeginRenderPass) VKF(vkCmdEndRenderPass) VKF(vkCmdBindPipeline) VKF(vkCmdDraw) VKF(vkCmdCopyImageToBuffer) VKF(vkCreateBuffer)
VKF(vkGetBufferMemoryRequirements) VKF(vkBindBufferMemory) VKF(vkMapMemory) VKF(vkQueueSubmit) VKF(vkQueueWaitIdle) VKF(vkResetCommandBuffer)
VKF(vkCreateBufferView) VKF(vkCreateDescriptorPool) VKF(vkAllocateDescriptorSets) VKF(vkUpdateDescriptorSets) VKF(vkCmdBindDescriptorSets)
VKF(vkCmdPushConstants) VKF(vkCmdDispatch) VKF(vkCmdPipelineBarrier)

static VkDevice g_dev;
static VkPhysicalDeviceMemoryProperties g_mem;
static VkQueue g_q;
static VkCommandBuffer g_cb;
static int g_fail = 0;

static void Check(bool ok, const char* what)
{
    printf("  %-70s %s\n", what, ok ? "OK" : "FAIL");
    g_fail += ok ? 0 : 1;
}

static uint32_t HostType(uint32_t bits)
{
    for (uint32_t i = 0; i < g_mem.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (g_mem.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                                      (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            return i;
    return 0;
}

static VkBuffer HostBuffer(VkDeviceSize size, VkBufferUsageFlags usage, uint32_t** map)
{
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VkBuffer b;
    vkCreateBuffer(g_dev, &bi, nullptr, &b);
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(g_dev, b, &r);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = HostType(r.memoryTypeBits);
    VkDeviceMemory m;
    vkAllocateMemory(g_dev, &ai, nullptr, &m);
    vkBindBufferMemory(g_dev, b, m, 0);
    void* p = nullptr;
    vkMapMemory(g_dev, m, 0, VK_WHOLE_SIZE, 0, &p);
    *map = static_cast<uint32_t*>(p);
    return b;
}

static VkBufferView View(VkBuffer b)
{
    VkBufferViewCreateInfo vi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    vi.buffer = b;
    vi.format = VK_FORMAT_R32_UINT;
    vi.range = VK_WHOLE_SIZE;
    VkBufferView v = VK_NULL_HANDLE;
    vkCreateBufferView(g_dev, &vi, nullptr, &v);
    return v;
}

static void Begin()
{
    vkResetCommandBuffer(g_cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(g_cb, &bi);
}
static void Submit()
{
    vkEndCommandBuffer(g_cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cb;
    vkQueueSubmit(g_q, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(g_q);
}
static void FullBarrier()
{
    VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    m.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    m.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0,
                         nullptr, 0, nullptr);
}

static bool Inside(float x, float y, const Circle& c)
{
    const float dx = (x - c.cx) * c.invSx, dy = y - c.cy;
    return dx * dx + dy * dy < c.r2;
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        printf("usage: nvgcuttest <vs.spv> <ps_early.spv>\n");
        return 2;
    }
    const std::vector<uint32_t> vsWords = Load(argv[1]), psWords = Load(argv[2]);
    // ---- 0. the SPIR-V side ----
    printf("== the goggles' kill patch\n");
    Circle circle;
    circle.cx = 20.5f;
    circle.cy = 30.5f;
    circle.r2 = 10.25f * 10.25f;
    circle.invSx = 0.5f;
    std::vector<uint32_t> killPs, killBase;
    int early = 0;
    const char* why = "";
    Check(GoggleKill(&psWords, circle, &killPs, &early, &why) && early == 1, "material shader: patched, its EarlyFragmentTests stripped (1)");
    int again = 0;
    StripEarlyTests(killPs, &again);
    Check(again == 0, "  ... none left in the patched module");
    Check(GoggleKill(nullptr, circle, &killBase, &early, &why) && early == 0, "the generated kill shader (depth-only pipelines): patched");
    Check(ExecutionModel(vsWords.data(), vsWords.size()) == 0 && ExecutionModel(psWords.data(), psWords.size()) == 4, "ExecutionModel: vertex 0, fragment 4");

    // ---- a device ----
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk)
        return 1;
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)GetProcAddress(vk, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define LI(name) name = (PFN_##name)vkGetInstanceProcAddr(inst, #name);
    LI(vkCreateInstance)
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS)
        return 1;
    LI(vkEnumeratePhysicalDevices) LI(vkGetPhysicalDeviceProperties) LI(vkCreateDevice) LI(vkGetDeviceProcAddr) LI(vkGetPhysicalDeviceMemoryProperties)
    uint32_t pdn = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(inst, &pdn, &phys);
    VkPhysicalDeviceProperties pp{};
    vkGetPhysicalDeviceProperties(phys, &pp);
    vkGetPhysicalDeviceMemoryProperties(phys, &g_mem);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueCount = 1;
    q.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &q;
    if (vkCreateDevice(phys, &dci, nullptr, &g_dev) != VK_SUCCESS)
        return 1;
#define LD(name) name = (PFN_##name)vkGetDeviceProcAddr(g_dev, #name);
    LD(vkGetDeviceQueue) LD(vkCreateCommandPool) LD(vkAllocateCommandBuffers) LD(vkBeginCommandBuffer) LD(vkEndCommandBuffer) LD(vkCreateImage)
    LD(vkGetImageMemoryRequirements) LD(vkAllocateMemory) LD(vkBindImageMemory) LD(vkCreateImageView) LD(vkCreateRenderPass) LD(vkCreateFramebuffer)
    LD(vkCreateShaderModule) LD(vkCreatePipelineLayout) LD(vkCreateDescriptorSetLayout) LD(vkCreateGraphicsPipelines) LD(vkCreateComputePipelines)
    LD(vkCmdBeginRenderPass) LD(vkCmdEndRenderPass) LD(vkCmdBindPipeline) LD(vkCmdDraw) LD(vkCmdCopyImageToBuffer) LD(vkCreateBuffer)
    LD(vkGetBufferMemoryRequirements) LD(vkBindBufferMemory) LD(vkMapMemory) LD(vkQueueSubmit) LD(vkQueueWaitIdle) LD(vkResetCommandBuffer)
    LD(vkCreateBufferView) LD(vkCreateDescriptorPool) LD(vkAllocateDescriptorSets) LD(vkUpdateDescriptorSets) LD(vkCmdBindDescriptorSets)
    LD(vkCmdPushConstants) LD(vkCmdDispatch) LD(vkCmdPipelineBarrier)
    printf("\n== the driver: %s\n", pp.deviceName);
    vkGetDeviceQueue(g_dev, 0, 0, &g_q);
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool;
    vkCreateCommandPool(g_dev, &cpi, nullptr, &pool);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool;
    cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(g_dev, &cai, &g_cb);

    // ---- 1 / 2. the compute: vknvgcut.cpp's layout ----
    VkDescriptorSetLayoutBinding b[3] = {};
    for (uint32_t i = 0; i < 3; ++i)
    {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 3;
    dl.pBindings = b;
    VkDescriptorSetLayout dsl;
    vkCreateDescriptorSetLayout(g_dev, &dl, nullptr, &dsl);
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &dsl;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pcr;
    VkPipelineLayout layout;
    vkCreatePipelineLayout(g_dev, &pl, nullptr, &layout);
    auto compute = [&](const uint32_t* w, size_t bytes, const char* entry) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = bytes;
        mi.pCode = w;
        VkShaderModule m = VK_NULL_HANDLE;
        vkCreateShaderModule(g_dev, &mi, nullptr, &m);
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = m;
        ci.stage.pName = entry;
        ci.layout = layout;
        VkPipeline p = VK_NULL_HANDLE;
        const VkResult r = vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p);
        return r == VK_SUCCESS ? p : VK_NULL_HANDLE;
    };
    printf("\n== the compute\n");
    const VkPipeline slots = compute(g_nvgVkSlotsCs, sizeof(g_nvgVkSlotsCs), "SlotsCS"), gather = compute(g_nvgVkGatherCs, sizeof(g_nvgVkGatherCs), "GatherCS");
    Check(slots && gather, "SlotsCS / GatherCS pipelines made");
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 16}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 8;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    VkDescriptorPool dpool;
    vkCreateDescriptorPool(g_dev, &dp, nullptr, &dpool);
    const uint32_t kWords = 3000;
    uint32_t *game, *mirror, *aux, *read;
    const VkBuffer gameB = HostBuffer(kWords * 4, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, &game);
    const VkBuffer mirrorB = HostBuffer(kWords * 4, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, &mirror);
    const VkBuffer auxB = HostBuffer(4096 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &aux);
    const VkBuffer readB = HostBuffer(4096 * 4, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT, &read);
    VkBufferView gameV = View(gameB), mirrorV = View(mirrorB), readV = View(readB);
    auto makeSet = [&](VkBufferView a, VkBufferView o) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &dsl;
        VkDescriptorSet s;
        vkAllocateDescriptorSets(g_dev, &ai, &s);
        VkDescriptorBufferInfo bi{auxB, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w[3] = {};
        for (int i = 0; i < 3; ++i)
        {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = s;
            w[i].dstBinding = i;
            w[i].descriptorCount = 1;
            w[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        }
        w[0].pTexelBufferView = &a;
        w[1].pTexelBufferView = &o;
        w[2].pBufferInfo = &bi;
        vkUpdateDescriptorSets(g_dev, 3, w, 0, nullptr);
        return s;
    };
    const VkDescriptorSet slotSet = makeSet(gameV, mirrorV), gatherSet = makeSet(gameV, readV);
    for (int variant = 0; variant < 2; ++variant)
    {
        const uint32_t stride = variant ? 8 : 5, phase = variant ? 3 : 0, n = 300;
        // slot s: count 100 + s % 7, instances s % 3, start 1000 + s; parts (102, 1009) (1 instance: s = 9), (105, 1012) (s = 12, 0
        // instances), (101, 1015) (s = 15, 0 inst: 15 % 3), (100, 1021) (s = 21, 0 inst), (103, 1031)(s = 31: 1 inst)
        for (uint32_t i = 0; i < kWords; ++i)
            game[i] = 0xABCD0000u + i, mirror[i] = 0xDEAD0000u + i;
        for (uint32_t s = 0; s < n; ++s)
        {
            uint32_t* a = game + phase + s * stride;
            a[0] = 100 + s % 7;
            a[1] = s % 3;
            a[2] = 1000 + s;
            a[3] = 7;
            a[4] = s;
        }
        memset(aux, 0, 4096 * 4);
        const uint32_t parts[][2] = {{102, 1009}, {101, 1013}, {103, 1031}, {100, 1028}};
        for (int i = 0; i < 4; ++i)
            aux[64 + 2 * i] = parts[i][0], aux[64 + 2 * i + 1] = parts[i][1];
        std::vector<uint32_t> before(game, game + kWords), mirrorBefore(mirror, mirror + kWords);
        const uint32_t stampW = 2500; // (the stamps past the slots, as vknvgcut.cpp's mirror: one word per slot)
        auto run = [&](uint32_t seq) {
            Begin();
            vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, slots);
            vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &slotSet, 0, nullptr);
            const uint32_t push[8] = {n, 4, 64, stride, phase, 8, stampW, seq};
            vkCmdPushConstants(g_cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, push);
            vkCmdDispatch(g_cb, (n + 63) / 64, 1, 1);
            FullBarrier();
            Submit();
        };
        run(1);
        bool ok = true;
        int moved = 0, culled = 0;
        for (uint32_t s = 0; s < n; ++s)
        {
            const uint32_t at = phase + s * stride;
            const uint32_t* g = before.data() + at;
            bool match = false;
            for (auto& p : parts)
                match = match || (p[0] == g[0] && p[1] == g[2]);
            if (!match || !g[0])
                ok = ok && mirror[at] == 0 && mirror[at + 1] == 0 && game[at + 1] == g[1];
            else if (!g[1])
            {
                ++culled; // (matched, 0 instances, not moved by this recording: emptied -- never stale args)
                ok = ok && mirror[at] == 0 && mirror[at + 1] == 0 && game[at + 1] == 0;
            }
            else
            {
                ++moved;
                ok = ok && memcmp(mirror + at, g, 20) == 0 && game[at + 1] == 0 && game[at] == g[0] && game[at + 2] == g[2] && mirror[stampW + s] == 1;
            }
        }
        for (uint32_t i = 0; i < kWords; ++i) // (words between slots untouched in both; the stamps apart)
            if ((i < phase || (i - phase) % stride >= 5 || (i - phase) / stride >= n) && (i < stampW || i >= stampW + n))
                ok = ok && game[i] == before[i] && mirror[i] == mirrorBefore[i];
        char line[160];
        snprintf(line, sizeof(line), "SlotsCS stride %u phase %u: every slot as the CPU model (%d moved, %d culled, counter %u)", stride, phase, moved, culled,
                 aux[8]);
        Check(ok && moved >= 1 && culled >= 1 && aux[8] == static_cast<uint32_t>(moved), line);
        std::vector<uint32_t> m1(mirror, mirror + kWords);
        run(1);
        snprintf(line, sizeof(line), "SlotsCS stride %u: the same recording again leaves the mirror as it was (moved already)", stride);
        Check(memcmp(m1.data(), mirror, kWords * 4) == 0 && aux[8] == static_cast<uint32_t>(moved), line);
        run(2);
        int left = 0;
        for (uint32_t s = 0; s < n; ++s)
            left += mirror[phase + s * stride + 1] != 0;
        snprintf(line, sizeof(line), "SlotsCS stride %u: another recording empties them (0 instances in the game's now): %d left", stride, left);
        Check(left == 0, line);
    }
    // GatherCS: slots 3, 9, 40 of a stride-5 buffer into readback slots 10..12
    {
        for (uint32_t i = 0; i < kWords; ++i)
            game[i] = i * 3 + 1;
        memset(read, 0xFF, 4096 * 4);
        aux[2048] = 3 * 5;
        aux[2049] = 9 * 5;
        aux[2050] = 40 * 5;
        Begin();
        vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, gather);
        vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &gatherSet, 0, nullptr);
        const uint32_t push[8] = {3, 2048, 10, 0, 0, 0, 0, 0};
        vkCmdPushConstants(g_cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, push);
        vkCmdDispatch(g_cb, 1, 1, 1);
        FullBarrier();
        Submit();
        bool ok = read[49] == 0xFFFFFFFFu && read[65] == 0xFFFFFFFFu;
        const uint32_t src[3] = {15, 45, 200};
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 5; ++k)
                ok = ok && read[(10 + i) * 5 + k] == game[src[i] + k];
        Check(ok, "GatherCS: three slots copied, the rest left 0xFFFFFFFF");
    }

    // ---- 3. the kill twins drawn ----
    printf("\n== the kill twins\n");
    const uint32_t W = 64, H = 48;
    auto image = [&](VkFormat f, VkImageUsageFlags u, VkImageAspectFlags aspect, VkImageView* view) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = f;
        ii.extent = {W, H, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = u | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImage im;
        vkCreateImage(g_dev, &ii, nullptr, &im);
        VkMemoryRequirements r;
        vkGetImageMemoryRequirements(g_dev, im, &r);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = r.size;
        for (uint32_t i = 0; i < g_mem.memoryTypeCount; ++i)
            if ((r.memoryTypeBits & (1u << i)) && (g_mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            {
                ai.memoryTypeIndex = i;
                break;
            }
        VkDeviceMemory m;
        vkAllocateMemory(g_dev, &ai, nullptr, &m);
        vkBindImageMemory(g_dev, im, m, 0);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = f;
        vi.subresourceRange = {aspect, 0, 1, 0, 1};
        vkCreateImageView(g_dev, &vi, nullptr, view);
        return im;
    };
    VkImageView colorV, depthV;
    const VkImage colorI = image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &colorV);
    const VkImage depthI = image(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, &depthV);
    auto renderPass = [&](bool colour) {
        VkAttachmentDescription a[2] = {};
        a[0].format = VK_FORMAT_R8G8B8A8_UNORM;
        a[0].samples = VK_SAMPLE_COUNT_1_BIT;
        a[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        a[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        a[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        a[1] = a[0];
        a[1].format = VK_FORMAT_D32_SFLOAT;
        VkAttachmentReference cr{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dr{colour ? 1u : 0u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp{};
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sp.colorAttachmentCount = colour ? 1 : 0;
        sp.pColorAttachments = colour ? &cr : nullptr;
        sp.pDepthStencilAttachment = &dr;
        VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rp.attachmentCount = colour ? 2 : 1;
        rp.pAttachments = colour ? a : a + 1;
        rp.subpassCount = 1;
        rp.pSubpasses = &sp;
        VkRenderPass r;
        vkCreateRenderPass(g_dev, &rp, nullptr, &r);
        VkImageView views[2] = {colorV, depthV};
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = r;
        fi.attachmentCount = colour ? 2 : 1;
        fi.pAttachments = colour ? views : views + 1;
        fi.width = W;
        fi.height = H;
        fi.layers = 1;
        VkFramebuffer fb;
        vkCreateFramebuffer(g_dev, &fi, nullptr, &fb);
        return std::make_pair(r, fb);
    };
    VkPipelineLayoutCreateInfo epl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout emptyLayout;
    vkCreatePipelineLayout(g_dev, &epl, nullptr, &emptyLayout);
    auto module = [&](const std::vector<uint32_t>& w) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = w.size() * 4;
        mi.pCode = w.data();
        VkShaderModule m = VK_NULL_HANDLE;
        vkCreateShaderModule(g_dev, &mi, nullptr, &m);
        return m;
    };
    uint32_t* out;
    const VkBuffer outB = HostBuffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &out);
    for (int colour = 1; colour >= 0; --colour)
    {
        const auto rp = renderPass(colour != 0);
        VkPipelineShaderStageCreateInfo st[2] = {};
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = module(vsWords);
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = module(colour ? killPs : killBase);
        const std::string entry = bpvr::vknvg::spv::EntryName(colour ? killPs : killBase);
        st[1].pName = entry.c_str();
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport vp{0, 0, (float)W, (float)H, 0, 1};
        VkRect2D sc{{0, 0}, {W, H}};
        VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vs.viewportCount = 1;
        vs.pViewports = &vp;
        vs.scissorCount = 1;
        vs.pScissors = &sc;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthTestEnable = VK_TRUE;
        ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_LESS;
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = 1;
        cbs.pAttachments = &ba;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.stageCount = 2;
        gp.pStages = st;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vs;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pDepthStencilState = &ds;
        gp.pColorBlendState = colour ? &cbs : nullptr; // (the depth-only twin: no blend state, as the game's depth pipelines)
        gp.layout = emptyLayout;
        gp.renderPass = rp.first;
        VkPipeline p = VK_NULL_HANDLE;
        const VkResult r = vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &gp, nullptr, &p);
        Check(r == VK_SUCCESS && p, colour ? "material twin (colour + depth, early tests stripped) made" : "depth-only twin with the added kill shader made");
        if (!p)
            continue;
        for (int pass = 0; pass < (colour ? 2 : 1); ++pass)
        {
            Begin();
            VkClearValue cv[2] = {};
            cv[colour ? 1 : 0].depthStencil = {1.0f, 0};
            VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rbi.renderPass = rp.first;
            rbi.framebuffer = rp.second;
            rbi.renderArea = sc;
            rbi.clearValueCount = colour ? 2 : 1;
            rbi.pClearValues = cv;
            vkCmdBeginRenderPass(g_cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
            vkCmdDraw(g_cb, 3, 1, 0, 0);
            vkCmdEndRenderPass(g_cb);
            VkBufferImageCopy bc{};
            bc.imageSubresource = {static_cast<VkImageAspectFlags>(pass == 0 && colour ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT), 0, 0, 1};
            bc.imageExtent = {W, H, 1};
            vkCmdCopyImageToBuffer(g_cb, pass == 0 && colour ? colorI : depthI, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, outB, 1, &bc);
            FullBarrier();
            Submit();
            int wrong = 0, in = 0;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                {
                    const bool inside = Inside(x + 0.5f, y + 0.5f, circle);
                    in += inside;
                    const uint32_t v = out[y * W + x];
                    bool written;
                    if (pass == 0 && colour)
                        written = v != 0; // (cleared to 0; the shader writes opaque colours)
                    else
                    {
                        float d;
                        memcpy(&d, &v, 4);
                        written = d < 0.75f; // (cleared to 1, the triangle at 0.5)
                    }
                    wrong += written == inside;
                }
            char line[160];
            snprintf(line, sizeof(line), "%s: %s nowhere inside the circle (%d px), everywhere outside -- %d wrong", colour ? "material twin" : "depth-only twin",
                     pass == 0 && colour ? "colour" : "depth", in, wrong);
            Check(wrong == 0, line);
        }
    }
    printf("\n%s (%d failure(s))\n", g_fail ? "FAILED" : "ALL OK", g_fail);
    return g_fail ? 1 : 0;
}
