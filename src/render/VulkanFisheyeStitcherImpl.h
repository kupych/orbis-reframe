#pragma once

// VulkanFisheyeStitcher's insides, shared by its two source files: the
// per-frame passes (VulkanFisheyeStitcher.cpp) and the device, pipelines and
// resources they run on (VulkanFisheyeStitcherSetup.cpp). Private: only
// those two include it.

#include "VulkanFisheyeStitcher.h"
#include "VulkanLut.h"
#include "VulkanEffects.h"
#include "VulkanSharpen.h"

#include <orbis-core/stitch/SeamColourBlend.h> // orbiscore::SeamVeilFade, the new stitcher's fade
#include <orbis-core/stitch/SeamCut.h>         // SeamCutStats, the cut pass's rows / patch
#include <orbis-core/stitch/SeamDepth.h> // orbiscore::SeamCosts, the cost pass's candidates / patch
#include <orbis-core/stitch/SeamFade.h>  // orbiscore::SeamFadeRows, the fade passes' patches
#include <orbis-core/stitch/SeamFlow.h>  // orbiscore::SeamFlowField, the seam flow texture

#include <vulkan/vulkan.h>

#include <unistd.h> // close() -- exported memory FDs

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace render {

// How many images a lens pair is: one when both lenses are halves of one
// decoded frame (a camera's proxy, LensSource::rect), whose barriers and
// semaphore are then the one image's.
inline int lensImages(const VulkanLensInput &f0, const VulkanLensInput &f1)
{
    return f1.image == f0.image ? 1 : 2;
}

// std140 layout matching fisheye_stitch.comp's `Params` uniform block.
struct ShaderParams {
    float w2l0[3][4];
    float w2l1[3][4];
    float outRot[3][4];
    float cxcy[4];
    float seam[4];
    float edge[4];
    int32_t dims[4];
    float meiA[4]; // xi0, xi1, fx0, fx1
    float meiB[4]; // fy0, fy1, -, accessory
    float kd0[4];  // lens 0 radial k1..k4
    float kd1[4];  // lens 1 radial k1..k4
    float rs[4];   // capture timing: active, useColumns, -, -
    float rsRot[2 * orbiscore::StitchGpuParams::kRsTaps]
               [4]; // per lens, rotation vectors (stitch world frame), -
    float pd0[4];   // lens 0 tangential p1, p2, thin-prism s1, s2
    float pd1[4];   // lens 1 likewise
    float sd[4];    // thin-prism s3, s4 of lens 0, then of lens 1
    float accA[4];  // accessory poly c0..c3
    float accB[4];  // accessory poly c4, c5, bare poly c0, c1
    float accC[4];  // bare poly c2..c5
    float seamA[4]; // depth-aware seam: axis xyz, active
    float seamU[4]; // seam-plane u xyz, half baseline (m)
    float seamV[4]; // seam-plane v xyz, ramp past the band (rad)
    float seamC[4]; // cost pass: q min, q max (1/m), patch elevation half-range (rad); cut pass:
                    // row max (rad)
    float seamQ[orbiscore::kSeamDepthBins]; // vec4[kSeamDepthBins / 4]: per-bin inverse distance
    float seamCF[orbiscore::kSeamDepthBins]
                [2];   // vec4[kSeamDepthBins / 2]: per-bin fade centre, half-width
    float lensCol[4];  // lens colour: log(lens 0 / lens 1) RGB (with the frame's residual), -
    float lensColS[4]; // its slope per radian of elevation, RGB, -
    float lensLocal[orbiscore::kSeamDepthBins][4]; // per-bin local correction RGB, -
    float lensVeil[orbiscore::kSeamDepthBins][4];  // per-bin veiling light RGB, -
    float seamCol[orbiscore::kSeamDepthBins][4];   // per-bin seam colour blend RGB, - (on: edge.z)
    float seamFlow[4];    // seam flow: active, strip half-height (rad), reach (rad), -
    int32_t seamFlowN[4]; // its grid: columns, rows, -, -
    float blur0[4];       // privacy blur: count, -, -, - (the regions: blurBuf)
    float ycc[3][4];    // lens Y'CbCr -> R'G'B' rows (orbiscore::YcbcrToRgbRows), lens frames only
    float lensModel[4]; // theta-polynomial (0/1), its theta^10 term of lens 0, 1, masks on (0/1)
    // vec4[kSeamDepthBins / 2]: per bin where lens 0's and lens 1's clear parts end (rad)
    float seamClear[orbiscore::kSeamDepthBins][2];
    // Per lens where its picture is in the sampled image (x, y, w, h, as
    // fractions), and the box its samples stay in (min uv, max uv).
    float lensRect[2][4];
    float lensBox[2][4];
    float cube[4]; // the camera's own cubemap: centre, side, overlap (px), on (0/1)
    float prd[4];  // tangential growth with r^2: pr1, pr2 of lens 0, then of lens 1
};
static_assert(sizeof(ShaderParams) == 9616, "ShaderParams must match the std140 UBO");
static_assert(sizeof(ShaderParams) == LensFrame::kParamsBytes,
              "LensFrame::params carries ShaderParams");
static_assert(LensSlot::kBlurCellsW == orbiscore::kBlurCellsPerQuad &&
                  LensSlot::kBlurCellsH == orbiscore::kMaxBlurQuads,
              "the blur cell table: a row of kBlurCellsPerQuad per quad");

// The privacy blur's regions as the shaders read them (BlurQuads at binding
// 10, fisheye_stitch_common.glsl): per region 6 vec4, in the stitch world
// frame. Room for orbiscore::kMaxBlurQuads.
constexpr int kBlurQuadVec4s = 6;
static_assert(kBlurQuadVec4s * 4 == LensFrame::kBlurQuadFloats,
              "LensFrame::blurQuads carries them");
constexpr VkDeviceSize kBlurQuadBytes =
    sizeof(float) * 4 * kBlurQuadVec4s * orbiscore::kMaxBlurQuads;

// Push constants for reframe_reproject.comp. 4 ints + 8 words, then the
// stabilization matrix as three vec4 columns (a mat3's std430 layout); the
// first column's w is Natural (view::Lens::panini), the second's Fisheye
// (view::Lens::fisheye) -- the block is exactly
// Vulkan's guaranteed 128 bytes, so it rides in the padding.
struct ReframePush {
    int32_t eqW;
    int32_t eqH;
    int32_t outW;
    int32_t outH;
    float yaw;
    float pitch;
    float roll;
    float fovY;
    float aspect;
    int32_t origin;      // the view's top-left in a canvas of views: x | y << 16 (x % 4 == 0,
                         // y % 2 == 0) ...
    int32_t canvas;      // ... and the canvas: width | height << 16; 0 = the view alone
    float distortion;    // view::Pose::distortion
    float stab[12];      // 3 columns, each a vec3 padded to 16 bytes (col-major);
                         // stab[3] = Natural, stab[7] = Fisheye
    float colorGrade[4]; // exposureEv, contrast%, saturation%, temperature%
    float colorLut[4];   // VulkanLutStore::pushValues
};
static_assert(sizeof(ReframePush) == 128, "ReframePush must match the compute push_constant block");

// Push constants for fisheye_view_nv12.comp: 4 ints + 8 words, then the
// stab mat3 as padded columns (stab[3] = Natural, stab[7] = Fisheye) and the
// grade -- the same
// tail as ReframePush.
struct ViewPush {
    int32_t pass;
    int32_t outW;
    int32_t outH;
    int32_t fmt; // 0 = NV12, 1 = RGBA, 2 = P010
    float yaw;
    float pitch;
    float roll;
    float fovY;
    float aspect;
    int32_t origin;   // the view's top-left in a canvas of views: x | y << 16 (x % 4 == 0,
                      // y % 2 == 0) ...
    int32_t canvas;   // ... and the canvas: width | height << 16; 0 = the view alone
    float distortion; // view::Pose::distortion
    float stab[12];
    float colorGrade[4];
    float colorLut[4];
};
static_assert(sizeof(ViewPush) == 128, "ViewPush must match the compute push_constant block");

// The exportable lens ring (render::LensFrame). Shared-owned: the stitcher
// holds it, and so does every LensSlot handle given out (its deleter marks the
// slot free), so slots -- and the device they live on, via keepAlive -- outlast
// the stitcher while a viewport still shows one.
struct LensRingCore {
    struct Slot {
        LensSlot pub;
        VkImage img[LensSlot::kImages] = {};
        VkDeviceMemory mem[LensSlot::kImages] = {};
        bool busy = false;
        uint64_t fill = 0;
    };

    VkDevice device = VK_NULL_HANDLE;
    std::shared_ptr<void> keepAlive; // the adopted device's owner
    std::mutex mx;
    std::condition_variable cv;
    std::vector<std::unique_ptr<Slot>> slots; // guarded by mx
    // The graphics memory had no room for another slot at this many: the
    // ring makes do with them until memoryCapUntil, then tries to grow again.
    size_t memoryCap = 0;                                 // guarded by mx
    std::chrono::steady_clock::time_point memoryCapUntil; // guarded by mx

    static std::atomic<uint64_t> nextId;

    ~LensRingCore()
    {
        for (auto &sl : slots)
            destroySlot(*sl);
    }

    void destroySlot(Slot &sl)
    {
        for (int i = 0; i < LensSlot::kImages; ++i) {
            if (sl.pub.fd[i] >= 0)
                ::close(sl.pub.fd[i]);
            if (sl.img[i])
                vkDestroyImage(device, sl.img[i], nullptr);
            if (sl.mem[i])
                vkFreeMemory(device, sl.mem[i], nullptr);
            sl.pub.fd[i] = -1;
            sl.img[i] = VK_NULL_HANDLE;
            sl.mem[i] = VK_NULL_HANDLE;
        }
    }
};

// Ring sizing: enough for the playback queue plus what a viewport holds (the
// shown frame and its frames in flight). Past kLensSlotsSoft a fill waits for
// a slot to come back; past kLensSlotsHard it fails instead of growing. A
// slot the graphics memory has no room for is waited for the same way, from
// the slots there are (LensRingCore::memoryCap), for kLensMemoryRetry before
// the ring tries to grow again.
constexpr size_t kLensSlotsSoft = 10;
constexpr size_t kLensSlotsHard = 16;
constexpr auto kLensSlotWait = std::chrono::milliseconds(250);
constexpr auto kLensMemoryRetry = std::chrono::seconds(1);

struct VulkanFisheyeStitcher::Impl {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps{};

    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    // Timestamp queries: 0 before the stitch, 1 after it, 2 after the reproject.
    VkQueryPool tsPool = VK_NULL_HANDLE; // null if the queue has no timestamps
    double tsPeriodNs = 0.0;
    StitchTiming timing;

    VkSampler sampler = VK_NULL_HANDLE;
    VkSamplerYcbcrConversion ycbcrConv = VK_NULL_HANDLE; // nv12 mode only
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    // The grade's LUTs (set 1 of the reproject and view pipelines).
    VulkanLutStore luts;
    // The clips' effects (set 2 of the same, read by their effects builds,
    // with the colour look's LUT from `luts` as set 3).
    VulkanEffectsRing effects;
    // A clip's sharpen: its views draw its canvas, which this sharpens and
    // writes into flatBuf (with the effects after it).
    VulkanSharpen sharpen;
    // The reproject and view pipeline layouts' sets: `first`, the LUTs and,
    // when there's a ring, the effects and the look's LUT. Returns how many.
    uint32_t setLayouts(VkDescriptorSetLayout first, VkDescriptorSetLayout out[4]) const
    {
        out[0] = first;
        out[1] = luts.layout();
        out[2] = effects.layout();
        out[3] = luts.layout();
        return effects.ready() ? 4 : 2;
    }

    bool adopted = false; // device is FFmpeg's -- don't destroy it
    // Adopted: FFmpeg's lock on `queue` -- the device is shared by every
    // decoder in the process, on other threads (initAdopt).
    std::function<void()> lockQueue, unlockQueue;

    // How long a call waits for its submission. Past it the GPU is taken to
    // be hung (or a lens frame's decode never finished): the call fails, but
    // the work stays the GPU's -- `pending` -- and the next call waits for it
    // again before it touches the command buffer, descriptors or buffers.
    static constexpr uint64_t kSubmitWaitNs = 5'000'000'000ULL;
    bool pending = false; // submitted on `fence`, not yet seen to finish
    bool lost = false;    // VK_ERROR_DEVICE_LOST: nothing more is submitted
    // What waits for the pending submission to finish before it runs: frees
    // of what that submission uses, and the hand-back of its lens slot.
    std::vector<std::function<void()>> afterPending;

    VkResult submit(const VkSubmitInfo &si)
    {
        if (lockQueue)
            lockQueue();
        const VkResult r = vkQueueSubmit(queue, 1, &si, fence);
        if (unlockQueue)
            unlockQueue();
        if (r == VK_ERROR_DEVICE_LOST)
            lost = true;
        if (r == VK_SUCCESS)
            pending = true;
        return r;
    }
    // Runs `fn` now, or once the pending submission has finished.
    void whenIdle(std::function<void()> fn)
    {
        if (pending)
            afterPending.push_back(std::move(fn));
        else
            fn();
    }
    void runAfterPending()
    {
        std::vector<std::function<void()>> run;
        run.swap(afterPending);
        for (auto &fn : run)
            fn();
    }
    // Waits for the submission on `fence`. Fails if it doesn't finish in
    // kSubmitWaitNs (it stays pending) or the device is lost (on a lost
    // device nothing runs any more, so what waited for it is let go).
    bool waitSubmitted(std::string &err)
    {
        const VkResult r = vkWaitForFences(device, 1, &fence, VK_TRUE, kSubmitWaitNs);
        if (r == VK_SUCCESS) {
            vkResetFences(device, 1, &fence);
            pending = false;
            runAfterPending();
            return true;
        }
        if (r == VK_ERROR_DEVICE_LOST) {
            lost = true;
            pending = false;
            runAfterPending();
            err = "the GPU device was lost";
        } else if (r == VK_TIMEOUT) {
            err = "the GPU didn't finish in " + std::to_string(kSubmitWaitNs / 1'000'000'000ULL) +
                  " s";
        } else {
            err = "waiting for the GPU failed, VkResult " + std::to_string(r);
        }
        return false;
    }
    // First thing in every call that records or touches the stitch's
    // resources: the last call's submission, if its wait gave up, finished.
    bool settle(std::string &err)
    {
        if (lost) {
            err = "the GPU device was lost";
            return false;
        }
        if (!pending)
            return true;
        if (waitSubmitted(err))
            return true;
        if (!lost)
            err = "still busy with the last frame: " + err;
        return false;
    }
    // Submits `c`, which reads both lens frames, once the decoder is done with
    // them -- it waits on each frame's timeline semaphore at its value and
    // signals it one higher -- and waits for it to finish. *r0 / *r1 (if
    // given) get the values signalled, `newLayout`, the layout `c` left the
    // images in, and `newAccess`, its last access to them in it, for the
    // decoder -- once submitted, even if the wait then
    // fails: the decoder's next use of the frames has to wait for it.
    // *submitted (if given): when it was submitted.
    bool submitAfterLenses(VkCommandBuffer c, const VulkanLensInput &f0, const VulkanLensInput &f1,
                           VkImageLayout newLayout, VkAccessFlags2 newAccess, VulkanLensOutcome *r0,
                           VulkanLensOutcome *r1, std::string &err,
                           std::chrono::steady_clock::time_point *submitted = nullptr)
    {
        const VkSemaphore sems[2] = {f0.semaphore, f1.semaphore};
        const uint64_t waitVals[2] = {f0.semWaitValue, f1.semWaitValue};
        const uint64_t signalVals[2] = {f0.semWaitValue + 1, f1.semWaitValue + 1};
        const VkPipelineStageFlags waitStages[2] = {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
        const uint32_t n = static_cast<uint32_t>(lensImages(f0, f1));
        VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        ts.waitSemaphoreValueCount = n;
        ts.pWaitSemaphoreValues = waitVals;
        ts.signalSemaphoreValueCount = n;
        ts.pSignalSemaphoreValues = signalVals;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.pNext = &ts;
        si.waitSemaphoreCount = n;
        si.pWaitSemaphores = sems;
        si.pWaitDstStageMask = waitStages;
        si.signalSemaphoreCount = n;
        si.pSignalSemaphores = sems;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &c;
        if (submitted)
            *submitted = std::chrono::steady_clock::now();
        if (submit(si) != VK_SUCCESS) {
            err = "vkQueueSubmit failed";
            return false;
        }
        if (r0)
            *r0 = {signalVals[0], newLayout, newAccess};
        if (r1)
            *r1 = {signalVals[1], newLayout, newAccess};
        return waitSubmitted(err);
    }
    // Before freeing resources our submissions use. Each submission is waited
    // on (its fence) before the call that made it returns, or, if that wait
    // gave up, before the next call goes on (settle), so on the shared,
    // adopted device there is nothing to wait for -- and a vkDeviceWaitIdle
    // there would race other threads' queue use.
    void idleBeforeFree()
    {
        if (!adopted)
            vkDeviceWaitIdle(device);
    }
    PFN_vkGetMemoryFdKHR getMemoryFd = nullptr; // exportable ring
    uint8_t deviceUuid[16] = {};
    std::shared_ptr<void> keepAlive;
    std::shared_ptr<LensRingCore> ring;
    bool nv12 = false; // stitchVk path: sample decoder NV12 images via ycbcr
    // The decoder's 2-plane format, the ycbcr conversion's: NV12, or P010
    // for 10-bit (initAdopt). Every image it hands over must have it.
    VkFormat lensFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    bool deepLens() const { return lensFormat != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM; }
    // The decoder's stream's matrix and range (initAdopt).
    orbiscore::YcbcrCoding ycbcr;
    // Cached ycbcr image views over the decoder's pooled images (nv12 mode).
    std::map<VkImage, VkImageView> nv12Views;

    // Dimension-dependent resources.
    int fw = 0, fh = 0, ew = 0, eh = 0;
    VkImage fisheye[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory fisheyeMem[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageView fisheyeView[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkBuffer staging = VK_NULL_HANDLE, ubo = VK_NULL_HANDLE, outBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE, uboMem = VK_NULL_HANDLE, outMem = VK_NULL_HANDLE;
    void *stagingMap = nullptr;
    void *uboMap = nullptr;
    void *outMap = nullptr;
    // Depth-aware seam measures (binding 5): the cost volume, (NCC, texture)
    // per bin x candidate, then the cut statistics, four vec4 per bin x row.
    static constexpr VkDeviceSize kSeamCostBytes =
        sizeof(float) * 2 * orbiscore::kSeamDepthBins * orbiscore::kSeamDepthCands;
    static constexpr VkDeviceSize kSeamBufBytes =
        kSeamCostBytes + sizeof(float) * 16 * orbiscore::kSeamDepthBins * orbiscore::kSeamCutRows;
    VkBuffer seamBuf = VK_NULL_HANDLE;
    VkDeviceMemory seamMem = VK_NULL_HANDLE;
    void *seamMap = nullptr;
    // The new stitcher's seam flow (binding 6): the frame's field as an
    // RGBA16F texture of its grid (1 x 1 of zeros until a field comes),
    // wrapping round in azimuth, clamped across, and under the grid's rows
    // one more: the fade's share per column in R (orbiscore::SeamFlowField::fade;
    // the GPU's own written by recordSeamFade). A frame whose field isn't
    // the one up (flowHeld) has it staged (ensureFlow) and copied in at the
    // start of its submission (recordFlowUpload). The image stays in
    // GENERAL from its first use on: seam_flow.comp binds it as a storage
    // image in every pass, so validation checks that layout at each
    // dispatch, though only the averaging pass writes it. The texture is
    // small; sampling it in GENERAL costs nothing measurable.
    VkSampler flowSampler = VK_NULL_HANDLE;
    VkImage flowImg = VK_NULL_HANDLE;
    VkDeviceMemory flowMem = VK_NULL_HANDLE;
    VkImageView flowView = VK_NULL_HANDLE;
    int flowW = 0, flowH = 0;
    VkBuffer flowStage = VK_NULL_HANDLE;
    VkDeviceMemory flowStageMem = VK_NULL_HANDLE;
    void *flowStageMap = nullptr;
    VkDeviceSize flowStageBytes = 0;
    std::shared_ptr<const orbiscore::SeamFlowField> flowHeld;
    bool flowCopy = false;  // flowStage waits to be copied into flowImg
    bool flowFresh = false; // flowImg is new: its layout is still UNDEFINED, not GENERAL
    // The privacy blur's cell colours (sampled at binding 8, written by pass
    // 5 through binding 9): RGBA16F, a row of orbiscore::kBlurCellsPerQuad per
    // quad. Made with the UBO (ensureUbo) and left in GENERAL from then on,
    // as flowImg.
    // The regions themselves (binding 10): host-visible, written with the
    // UBO for each submission (writeParams).
    VkBuffer blurBuf = VK_NULL_HANDLE;
    VkDeviceMemory blurMem = VK_NULL_HANDLE;
    void *blurMap = nullptr;
    VkSampler blurCellSampler = VK_NULL_HANDLE; // nearest: texelFetch only
    VkImage blurCellImg = VK_NULL_HANDLE;
    VkDeviceMemory blurCellMem = VK_NULL_HANDLE;
    VkImageView blurCellView = VK_NULL_HANDLE;
    bool ensureBlurCells(std::string &err);
    // Pass 5 for p's quads into the begun `cmd` (the stitch pipeline, its set
    // bound to this frame's lenses), the table left readable by every later
    // stage. Nothing without quads.
    void recordBlurCells(VkCommandBuffer cmd, const orbiscore::StitchGpuParams &p);
    // The seam flow's strips (binding 7, pass 4), device-local: the seam
    // flow (below) reads them.
    VkBuffer stripBuf = VK_NULL_HANDLE;
    VkDeviceMemory stripMem = VK_NULL_HANDLE;
    void *stripMap = nullptr;
    VkDeviceSize stripBytes = 0;
    // The seam flow on the GPU (VulkanSeamFlow.cpp, seam_flow.comp): its
    // pipeline (built when first used), per pyramid scale the shader's
    // scratch layout, the ring of the last frames' fields.
    struct SeamFlowScale {
        int W = 0, H = 0, f = 1, npx = 0, npy = 0;
        float sx = 1;
        int img = 0, grad = 0, patches = 0, dense = 0; // offsets into work, floats
    };
    struct {
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkBuffer work = VK_NULL_HANDLE, ring = VK_NULL_HANDLE;
        VkDeviceMemory workMem = VK_NULL_HANDLE, ringMem = VK_NULL_HANDLE;
        int cols = 0, rows = 0;            // the grid the buffers are for
        float radX = 0, radY = 0;          // radians per strip pixel
        float reachRad = 0;                // the grid's (readSeamFlow)
        std::vector<SeamFlowScale> scales; // finest first
        int slot = 0;                      // the ring slot the next frame goes into
        int count = 0;                     // frames held
        int anchor = 0;                    // offset into work of the anchored strips (floats)
        // The fade (orbiscore::SeamFadeFrame on the GPU): per ring slot both
        // lenses' patch means, fadeN patch centres from strip row fadeRow0;
        // the colour table it's solved with; per column the share, before
        // and after the spread (offsets into work, floats).
        int fadeMeans = 0, fadeColour = 0, fadeRaw = 0, fadeMax = 0;
        int fadeN = 0, fadeRow0 = 0;
    } sf;
    // The pipeline, the buffers for params' grid, the set pointed at the
    // strips and the texture (both made here if they aren't yet). Before
    // recording.
    bool ensureSeamFlow(const orbiscore::StitchGpuParams &p, std::string &err);
    // The fade's share per column from the ring's patch means and p's seam
    // colour (orbiscore::SeamFadeWindow::solve) into the texture's fade row,
    // where p stitches with the GPU's own field and its seam colour blend;
    // nothing otherwise. Before the passes that sample the texture.
    void recordSeamFade(VkCommandBuffer cmd, const orbiscore::StitchGpuParams &p);
    // The flow of the strips in stripBuf added to the window and its mean
    // written into the flow texture, into the begun `cmd`; the texture left
    // readable by every later stage.
    void recordSeamFlow(VkCommandBuffer cmd);
    bool buildSeamFlowPipeline(std::string &err);
    // A one-off submission of what `rec` records into `cmd`, waited on (the
    // seam flow's tool and test calls).
    bool submitOnce(const std::function<void(VkCommandBuffer)> &rec, std::string &err);
    void destroySeamFlow();         // the buffers
    void destroySeamFlowPipeline(); // and the pipeline
    // The flow texture for a frame's params: (re)made at the field's size
    // (with seamFlowGpu, the grid's), the field staged when it isn't the
    // one up. Before recording.
    bool ensureFlow(const orbiscore::StitchGpuParams &p, std::string &err);
    // The staged field copied into the texture, into the begun `cmd`; left
    // readable by every later stage. Nothing when nothing is staged.
    void recordFlowUpload(VkCommandBuffer cmd);
    // The strip buffer holding `bytes` (grows only), bound at 7 in both sets.
    bool ensureStrips(VkDeviceSize bytes, std::string &err);

    // Reproject pass (stitchAndReframeVk): equirect OutBuf -> rectilinear NV12.
    VkDescriptorSetLayout rfSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool rfDescPool = VK_NULL_HANDLE;
    VkDescriptorSet rfSet = VK_NULL_HANDLE;
    VkPipelineLayout rfPipeLayout = VK_NULL_HANDLE;
    VkPipeline rfPipeline = VK_NULL_HANDLE;
    VkBuffer flatBuf = VK_NULL_HANDLE; // host-visible flat output (NV12 or RGBA)
    VkDeviceMemory flatMem = VK_NULL_HANDLE;
    void *flatMap = nullptr;
    VkDeviceSize flatBytes = 0; // size backing flatBuf

    // Fused fisheye -> view pass (renderViewVk): the stitch's set layout, its
    // own set (binding 3 = flatBuf) and push constants.
    VkDescriptorSet vwSet = VK_NULL_HANDLE;
    VkPipelineLayout vwPipeLayout = VK_NULL_HANDLE;
    VkPipeline vwPipeline = VK_NULL_HANDLE;

    // The reproject and view passes' view-shape builds (EmbeddedShaders.h),
    // for a view with Natural or Fisheye above 0, and their effects builds,
    // for a clip with effects: made the first time one is drawn, by
    // (shaped | effects << 1), [0] unused. If one can't be made it is said
    // once and the view is drawn without them.
    VkPipeline rfVariants[4] = {};
    VkPipeline vwVariants[4] = {};
    bool rfVariantFailed[4] = {}, vwVariantFailed[4] = {};
    // Fused fisheye -> equirectangular export pipelines (plain, and with
    // EFFECTS for a clip's creative look LUT), built lazily on vwPipeLayout.
    VkPipeline eqPipelines[2] = {};
    bool eqPipelineFailed[2] = {};
    // The pipeline of the reproject (`reframe`) or view pass for a view,
    // `shaped` (view::Lens::shaped) or not, with the clip's `effects`
    // (fx::Render::any) or not.
    VkPipeline viewPassPipeline(bool reframe, bool shaped, bool effects = false);
    VkPipeline equirectPassPipeline(bool hasLook);

    // (Re)allocate the host-visible flat output buffer to hold `bytes`. Grows
    // only, so switching NV12 <-> RGBA or sizes doesn't thrash.
    bool ensureFlat(VkDeviceSize bytes, std::string &err);

    bool findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags want, uint32_t &out) const
    {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want) {
                out = i;
                return true;
            }
        }
        return false;
    }

    // A buffer the CPU reads back every frame: host-cached if the device has
    // it. Plain HOST_VISIBLE|COHERENT system memory is write-combined, and CPU
    // reads from it run at ~0.3 GB/s (tools/playback_bench: 100 ms to copy a
    // 3840x1920 RGBA frame, vs 1 ms for the stitch itself).
    bool makeReadbackBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer &buf,
                            VkDeviceMemory &mem, void **map);

    bool makeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags mprops,
                    VkBuffer &buf, VkDeviceMemory &mem, void **map);

    void destroyResources();

    void tsReset()
    {
        if (tsPool)
            vkCmdResetQueryPool(cmd, tsPool, 0, 3);
    }
    void tsWrite(VkPipelineStageFlagBits stage, uint32_t query)
    {
        if (tsPool)
            vkCmdWriteTimestamp(cmd, stage, tsPool, query);
    }
    // After the fence: fill timing.stitchGpuMs (and reframeGpuMs if `reframe`).
    void tsRead(bool reframe)
    {
        timing.stitchGpuMs = timing.reframeGpuMs = -1.0;
        if (!tsPool)
            return;
        uint64_t t[3] = {};
        const uint32_t n = reframe ? 3 : 2;
        if (vkGetQueryPoolResults(device, tsPool, 0, n, sizeof t, t, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return;
        timing.stitchGpuMs = (t[1] - t[0]) * tsPeriodNs * 1e-6;
        if (reframe)
            timing.reframeGpuMs = (t[2] - t[1]) * tsPeriodNs * 1e-6;
    }

    // fill + measure pass + stitch pass, into the already-begun `cmd`.
    void recordStitchPasses(int eqW, int eqH);

    // nv12 mode: a cached ycbcr-conversion view over one of the decoder's
    // pooled 2-plane images.
    VkImageView nv12ViewFor(VkImage img, VkFormat fmt);

    // UBO + seam cost buffer + blur region buffer, created once, and bound
    // (0, 5 and 10) in both the stitch set and the view set.
    bool ensureUbo(std::string &err);

    // `sp` (packed from `p`) into the UBO and p's blur regions into blurBuf,
    // for the submission about to be recorded; after ensureUbo. False, with
    // nothing written, when p has more regions than blurBuf holds: the frame
    // must not be stitched with some left out.
    bool writeParams(const ShaderParams &sp, const orbiscore::StitchGpuParams &p, std::string &err);

    // The equirect output SSBO (stitch set binding 3), plus ensureUbo(). Both
    // modes.
    bool ensureOutput(int new_, int neh, std::string &err);

    // One exportable image with its own dedicated memory, and the memory's FD.
    bool makeExportImage(VkFormat fmt, int w, int h, VkImage &img, VkDeviceMemory &mem,
                         uint64_t &size, int &fd, std::string &err);

    // A free ring slot for lensW x lensH lenses and a flowW x flowH seam flow
    // field, marked busy -- reusing one, allocating a new one, or waiting for
    // one to come back.
    LensRingCore::Slot *acquireLensSlot(int lensW, int lensH, int flowW, int flowH,
                                        std::string &err);

    bool ensureResources(int nfw, int nfh, int new_, int neh, std::string &err);
};

} // namespace render
