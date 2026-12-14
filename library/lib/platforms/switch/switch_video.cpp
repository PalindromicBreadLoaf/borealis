/*
Copyright 2020 Adubbz
Copyright 2020-2021 Luis Scheurenbrand
Copyright 2021 natinusala

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

#include <borealis/core/application.hpp>
#include <borealis/platforms/switch/switch_stereo.hpp>
#include <borealis/platforms/switch/switch_video.hpp>

// nanovg implementation
#include <nanovg_dk.h>

#include <algorithm>
#include <cstdlib>

#define HANDHELD_WIDTH 1280.0f
#define HANDHELD_HEIGHT 720.0f

#define DOCKED_WIDTH 1920.f
#define DOCKED_HEIGHT 1080.f

#define IMAGES_POOL_SIZE 4 * 1024 * 1024
#define CODE_POOL_SIZE 128 * 1024
#define DATA_POOL_SIZE 1 * 1024 * 1024

namespace brls
{

static constexpr const unsigned STATIC_CMD_SIZE = 0x1000;

static bool stereoActive = false;

struct StereoRects
{
    DkImageRect left;
    DkImageRect right;
};

static StereoRects stereoRects { {}, {} };

static StereoRects computeStereoRects(uint32_t width, uint32_t height, const StereoMenuParams& params)
{
    const uint32_t eyeWidth = width / 2;
    if (!params.labo)
        return { { 0, 0, 0, eyeWidth, height, 1 }, { eyeWidth, 0, 0, width - eyeWidth, height, 1 } };

    const uint32_t size      = static_cast<uint32_t>(std::clamp(params.sizePercent, 30, 100));
    const uint32_t contentW  = std::max(1u, eyeWidth * size / 100);
    const uint32_t contentH  = std::max(1u, height * size / 100);
    const int centeredX      = static_cast<int>((eyeWidth - contentW) / 2);
    const int centeredY      = static_cast<int>((height - contentH) / 2);
    const int userX          = std::clamp(params.xShiftPercent, -100, 100) * centeredX / 100;
    const int userY          = std::clamp(params.yShiftPercent, -100, 100) * centeredY / 100;
    const uint32_t y         = static_cast<uint32_t>(centeredY + userY);
    const uint32_t leftX     = static_cast<uint32_t>(centeredX + userX);
    const uint32_t rightX    = static_cast<uint32_t>(static_cast<int>(eyeWidth) + centeredX - userX);
    return { { leftX, y, 0, contentW, contentH, 1 }, { rightX, y, 0, contentW, contentH, 1 } };
}

SwitchVideoContext::SwitchVideoContext()
{
    stereoActive = false;

    // Get display resolution change event
    Result rc = appletGetDefaultDisplayResolutionChangeEvent(&this->defaultDisplayResolutionChangeEvent);

    if (R_FAILED(rc))
    {
        Logger::warning("switch: failed to get default display resolution change event ({:#x}), falling back to operation mode change event", rc);
        Logger::warning("switch: resolution might not change properly when docking while the app is running using 3rd party docks!");
        this->displayResolutionChangeEventReady = false; // default is true
    }

    // Setup scaling
    this->updateWindowSize();

    // Init deko
    this->device = dk::DeviceMaker {}.create();
    this->queue  = dk::QueueMaker { this->device }.setFlags(DkQueueFlags_Graphics).create();

    this->imagesPool.emplace(device, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, IMAGES_POOL_SIZE);
    this->codePool.emplace(device, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code, CODE_POOL_SIZE);
    this->dataPool.emplace(device, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, DATA_POOL_SIZE);

    this->cmdbuf            = dk::CmdBufMaker { device }.create();
    CMemPool::Handle cmdmem = this->dataPool->allocate(STATIC_CMD_SIZE);
    cmdbuf.addMemory(cmdmem.getMemBlock(), cmdmem.getOffset(), cmdmem.getSize());

    this->blitCmdbuf        = dk::CmdBufMaker { device }.create();
    CMemPool::Handle blitmem = this->dataPool->allocate(STATIC_CMD_SIZE);
    blitCmdbuf.addMemory(blitmem.getMemBlock(), blitmem.getOffset(), blitmem.getSize());

    // Create framebuffer resources
    this->createFramebufferResources();

    // Create renderer and nvg context
    this->renderer.emplace(this->framebufferWidth, this->framebufferHeight, this->device, this->queue, *this->imagesPool, *this->codePool, *this->dataPool);
    this->nvgContext = nvgCreateDk(&*this->renderer, NVG_ANTIALIAS | NVG_STENCIL_STROKES);

    Application::setWindowSize(this->framebufferWidth, this->framebufferHeight);

    setSwapInterval(VideoContext::swapInterval);
}

void SwitchVideoContext::createFramebufferResources()
{
    // Create layout for the depth buffer
    dk::ImageLayout depthBufferLayout;
    dk::ImageLayoutMaker { this->device }
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)
        .setFormat(DkImageFormat_S8)
        .setDimensions(this->framebufferWidth, this->framebufferHeight)
        .initialize(depthBufferLayout);

    // Create the depth buffer
    this->depthBufferHandle = this->imagesPool->allocate(depthBufferLayout.getSize(), depthBufferLayout.getAlignment());
    this->depthBuffer.initialize(depthBufferLayout, depthBufferHandle.getMemBlock(), depthBufferHandle.getOffset());

    // In stereo mode the UI is drawn to this image first then squeezed into both halves of the
    // framebuffer.
    if (this->stereoEnabled)
    {
        dk::ImageLayout stereoLayout;
        dk::ImageLayoutMaker { this->device }
            .setFlags(DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)
            .setFormat(DkImageFormat_RGBA8_Unorm)
            .setDimensions(this->framebufferWidth, this->framebufferHeight)
            .initialize(stereoLayout);
        this->stereoTargetHandle = this->imagesPool->allocate(stereoLayout.getSize(), stereoLayout.getAlignment());
        this->stereoTarget.initialize(stereoLayout, stereoTargetHandle.getMemBlock(), stereoTargetHandle.getOffset());
    }

    // Create layout for the framebuffers
    dk::ImageLayout framebufferLayout;
    dk::ImageLayoutMaker { device }
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(this->framebufferWidth, this->framebufferHeight)
        .initialize(framebufferLayout);

    // Create the framebuffers
    std::array<DkImage const*, FRAMEBUFFERS_COUNT> fbArray;
    uint64_t fbSize  = framebufferLayout.getSize();
    uint32_t fbAlign = framebufferLayout.getAlignment();

    for (unsigned i = 0; i < FRAMEBUFFERS_COUNT; i++)
    {
        // Allocate a framebuffer
        framebuffersHandles[i] = this->imagesPool->allocate(fbSize, fbAlign);
        this->framebuffers[i].initialize(framebufferLayout, framebuffersHandles[i].getMemBlock(), framebuffersHandles[i].getOffset());

        // Generate a command list that binds it
        dk::ImageView colorTarget { this->stereoEnabled ? this->stereoTarget : this->framebuffers[i] }, depthTarget { depthBuffer };
        this->cmdbuf.bindRenderTargets(&colorTarget, &depthTarget);
        framebuffersCmdLists[i] = this->cmdbuf.finishList();

        // Fill in the array for use later by the swapchain creation code
        fbArray[i] = &this->framebuffers[i];
    }

    // Create the swapchain using the framebuffers
    this->swapchain = dk::SwapchainMaker { this->device, nwindowGetDefault(), fbArray }.create();

    // Generate the main rendering cmdlist
    this->recordStaticCommands();
    this->recordStereoBlits();
}

void SwitchVideoContext::recordStereoBlits()
{
    this->blitCmdbuf.clear();
    if (!this->stereoEnabled)
        return;

    const uint32_t width  = static_cast<uint32_t>(this->framebufferWidth);
    const uint32_t height = static_cast<uint32_t>(this->framebufferHeight);
    const uint32_t shift  = static_cast<uint32_t>(std::min<int>(std::abs(this->stereoParams.depth), width / 8));
    const uint32_t crop_w = width - shift;
    const bool pop_out    = this->stereoParams.depth >= 0;

    const DkImageRect left_src { pop_out ? 0u : shift, 0, 0, crop_w, height, 1 };
    const DkImageRect right_src { pop_out ? shift : 0u, 0, 0, crop_w, height, 1 };
    stereoRects                     = computeStereoRects(width, height, this->stereoParams);
    const DkImageRect left_dst      = stereoRects.left;
    const DkImageRect right_dst     = stereoRects.right;

    for (unsigned i = 0; i < FRAMEBUFFERS_COUNT; i++)
    {
        dk::ImageView src { this->stereoTarget }, dst { this->framebuffers[i] };
        if (this->stereoParams.labo)
        {
            this->blitCmdbuf.bindRenderTargets(&dst);
            this->blitCmdbuf.clearColor(0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
        }
        this->blitCmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        this->blitCmdbuf.blitImage(src, left_src, dst, left_dst, DkBlitFlag_FilterLinear);
        this->blitCmdbuf.blitImage(src, right_src, dst, right_dst, DkBlitFlag_FilterLinear);
        this->stereoBlitLists[i] = this->blitCmdbuf.finishList();
    }
}

void SwitchVideoContext::setStereo(bool enabled, const StereoMenuParams& params)
{
    if (enabled == this->stereoEnabled && (!enabled || params == this->stereoParams))
        return;

    const bool target_changes = enabled != this->stereoEnabled;
    this->stereoEnabled       = enabled;
    this->stereoParams        = params;
    stereoActive              = enabled;

    if (target_changes)
    {
        this->resetFramebuffer();
    }
    else
    {
        this->queue.waitIdle();
        this->recordStereoBlits();
    }
}

void setStereoMenu(bool enabled, const StereoMenuParams& params)
{
    if (auto* context = static_cast<SwitchVideoContext*>(Application::getPlatform()->getVideoContext()))
        context->setStereo(enabled, params);
}

bool isStereoMenuActive()
{
    return stereoActive;
}

void stereoMenuTouchToUi(float& x, float& y)
{
    constexpr float panelW = 1280.0f, panelH = 720.0f;
    const bool rightEye    = x >= panelW / 2.0f;
    const DkImageRect& r   = rightEye ? stereoRects.right : stereoRects.left;
    if (r.width == 0 || r.height == 0)
        return;
    x = (x - static_cast<float>(r.x)) / static_cast<float>(r.width) * panelW;
    y = (y - static_cast<float>(r.y)) / static_cast<float>(r.height) * panelH;
}

void SwitchVideoContext::recordStaticCommands()
{
    // This method should always be called AFTER initializing the theme variant
    // since the static clear command uses the theme background color

    // Initialize state structs with deko3d defaults
    dk::RasterizerState rasterizerState;
    dk::ColorState colorState;
    dk::ColorWriteState colorWriteState;
    dk::BlendState blendState;

    // Configure the viewport and scissor
    this->cmdbuf.setViewports(0, { { 0.0f, 0.0f, this->framebufferWidth, this->framebufferHeight, 0.0f, 1.0f } });
    this->cmdbuf.setScissors(0, { { 0, 0, static_cast<uint32_t>(this->framebufferWidth), static_cast<uint32_t>(this->framebufferHeight) } });

    // Clear the color and depth buffers
    Theme theme              = Application::getTheme();
    NVGcolor backgroundColor = theme["brls/background"];
    this->cmdbuf.clearColor(0, DkColorMask_RGBA, backgroundColor.r, backgroundColor.g, backgroundColor.b, 1.0f);

    this->cmdbuf.clearDepthStencil(true, 1.0f, 0xFF, 0);

    // Bind required state
    this->cmdbuf.bindRasterizerState(rasterizerState);
    this->cmdbuf.bindColorState(colorState);
    this->cmdbuf.bindColorWriteState(colorWriteState);

    this->renderCmdlist = cmdbuf.finishList();
}

void SwitchVideoContext::updateWindowSize()
{
    // First try to get actual resolution with GetDefaultDisplayResolution
    int32_t width, height;
    Result rc = appletGetDefaultDisplayResolution(&width, &height);
    if (R_SUCCEEDED(rc))
    {
        this->framebufferWidth  = (float)width;
        this->framebufferHeight = (float)height;
    }
    // If it failed, use hardcoded resolutions as fallback
    else
    {
        Logger::warning("switch: failed to detect display resolution ({:#x}), falling back to hardcoded resolution");

        switch (appletGetOperationMode())
        {
            case AppletOperationMode_Handheld:
                this->framebufferWidth  = HANDHELD_WIDTH;
                this->framebufferHeight = HANDHELD_HEIGHT;
                break;
            case AppletOperationMode_Console:
                this->framebufferWidth  = DOCKED_WIDTH;
                this->framebufferHeight = DOCKED_HEIGHT;
                break;
            default:
                return;
        }
    }

    Application::onWindowResized(roundf(this->framebufferWidth), roundf(this->framebufferHeight));

    if (this->renderer.has_value())
        this->renderer->UpdateViewBounds(this->framebufferWidth, this->framebufferHeight);
}

void SwitchVideoContext::clear(NVGcolor color)
{
    // Unimplemented here (clear is made using a static command ran every frame)
}

void SwitchVideoContext::resetState()
{
    // Unimplemented
}

void SwitchVideoContext::resetFramebuffer()
{
    brls::Logger::error("resetFramebuffer");
    this->destroyFramebufferResources();
    this->updateWindowSize();
    this->createFramebufferResources();
}

void SwitchVideoContext::beginFrame()
{
    // Poll the display resolution change event
    if (this->displayResolutionChangeEventReady && R_SUCCEEDED(eventWait(&this->defaultDisplayResolutionChangeEvent, 0)))
        this->resetFramebuffer();

    this->imageSlot = this->queue.acquireImage(this->swapchain);

    // Run the command list that attaches said framebuffer to the queue
    this->queue.submitCommands(this->framebuffersCmdLists[this->imageSlot]);

    // Run the main rendering command list
    queue.submitCommands(this->renderCmdlist);
}

void SwitchVideoContext::endFrame()
{
    if (this->stereoEnabled)
        queue.submitCommands(this->stereoBlitLists[this->imageSlot]);

    // Now that we are done rendering, present it to the screen
    queue.presentImage(this->swapchain, this->imageSlot);
}

void SwitchVideoContext::setSwapInterval(int interval)
{
    VideoContext::swapInterval = interval;
    swapchain.setSwapInterval(interval);
}

void SwitchVideoContext::destroyFramebufferResources()
{
    // Return early if we have nothing to destroy
    if (!this->swapchain)
        return;

    // Make sure the queue is idle before destroying anything
    this->queue.waitIdle();

    // Clear the static cmdbuf, destroying the static cmdlists in the process
    this->cmdbuf.clear();

    // Destroy the swapchain
    this->swapchain.destroy();

    // Destroy the framebuffers
    for (unsigned i = 0; i < FRAMEBUFFERS_COUNT; i++)
        framebuffersHandles[i].destroy();

    // Destroy the depth buffer
    depthBufferHandle.destroy();

    if (this->stereoTargetHandle)
        this->stereoTargetHandle.destroy();
}

void SwitchVideoContext::appletCallback(AppletHookType hookType)
{
    // Only reset framebuffer if the display resolution change event isn't ready
    if (hookType == AppletHookType_OnOperationMode && !this->displayResolutionChangeEventReady)
        resetFramebuffer();
}

NVGcontext* SwitchVideoContext::getNVGContext()
{
    return this->nvgContext;
}

SwitchVideoContext::~SwitchVideoContext()
{
    // Destroy the framebuffer resources. This should be done first.
    this->destroyFramebufferResources();

    // Cleanup vg. This needs to be done first as it relies on the renderer.
    nvgDeleteDk(this->nvgContext);

    // Destroy the renderer
    this->renderer.reset();
}

double SwitchVideoContext::getScaleFactor()
{
    return 1.0;
}

dk::Device SwitchVideoContext::getDeko3dDevice() { return device; }

dk::Queue SwitchVideoContext::getQueue() { return queue; }

dk::Image* SwitchVideoContext::getFramebuffer()
{
    return &framebuffers[imageSlot];
}

CDescriptorSet<4096U> *SwitchVideoContext::getImageDescriptor() { return renderer->GetImageDescriptor(); }

int SwitchVideoContext::allocateImageIndex() { return renderer->AllocateImageIndex(); }

void SwitchVideoContext::queueWaitFence(DkFence* fence)
{
    dkQueueWaitFence(this->queue, fence);
}

void SwitchVideoContext::queueSignalFence(DkFence* fence, bool flash)
{
    dkQueueSignalFence(this->queue, fence, flash);
}

void SwitchVideoContext::queueFlush()
{
    dkQueueFlush(this->queue);
}

} // namespace brls
