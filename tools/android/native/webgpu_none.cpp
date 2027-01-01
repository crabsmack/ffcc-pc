// tools/android/native/webgpu_none.cpp: a stand-in for Dawn in the Android build, until its Android package is on the machine
// WebGPU's calls as Aurora makes them, drawing nothing. It answers as Dawn's Null backend does
// (FFCC_BACKEND=null), so the game's own code can be linked and run headless. Never in a package.
#include <webgpu/webgpu.h>
#include <dawn/native/DawnNative.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <vector>

namespace {
struct Object {
    std::atomic<int> refs{1};
    void* bytes = nullptr;   // a buffer's
    ~Object() { std::free(bytes); }
};
template <typename T>
T make() {
    return reinterpret_cast<T>(new Object);
}
void add_ref(void* p) { ++static_cast<Object*>(p)->refs; }
void release(void* p) {
    if (p && --static_cast<Object*>(p)->refs == 0) delete static_cast<Object*>(p);
}

// Callbacks that Dawn would make later: at the next ProcessEvents or WaitAny, never from inside the call that asked.
std::mutex g_m;
std::vector<std::function<void()>> g_later;
WGPUFuture later(std::function<void()> f) {
    static uint64_t id = 0;
    std::lock_guard<std::mutex> g(g_m);
    g_later.push_back(std::move(f));
    return {++id};
}
void run_later() {
    std::vector<std::function<void()>> v;
    {
        std::lock_guard<std::mutex> g(g_m);
        v.swap(g_later);
    }
    for (auto& f : v) f();
}
constexpr WGPUStringView kNone = WGPU_STRING_VIEW_INIT;
constexpr WGPUFeatureName kFeatures[] = {WGPUFeatureName_CoreFeaturesAndLimits, WGPUFeatureName_TextureCompressionBC,
                                         WGPUFeatureName_TextureComponentSwizzle, WGPUFeatureName_DualSourceBlending,
                                         WGPUFeatureName_ImplicitDeviceSynchronization};
WGPUStatus limits(WGPULimits* l) {
    WGPUChainedStruct* const next = l->nextInChain;
    *l = WGPU_LIMITS_INIT;
    l->nextInChain = next;
    l->maxTextureDimension1D = l->maxTextureDimension2D = 8192;
    l->maxTextureDimension3D = l->maxTextureArrayLayers = 2048;
    l->maxBindGroups = 4;
    l->maxDynamicUniformBuffersPerPipelineLayout = 8;
    l->maxDynamicStorageBuffersPerPipelineLayout = 4;
    l->maxStorageBuffersPerShaderStage = 8;
    l->maxUniformBufferBindingSize = 65536;
    l->maxStorageBufferBindingSize = 128u << 20;
    l->minUniformBufferOffsetAlignment = l->minStorageBufferOffsetAlignment = 256;
    l->maxBufferSize = 256u << 20;
    l->maxVertexAttributes = 16;
    l->maxImmediateSize = 64;
    return WGPUStatus_Success;
}
}  // namespace

dawn::native::DawnInstanceDescriptor::DawnInstanceDescriptor() {}

extern "C" {
// --- the ones that answer something
void wgpuAdapterGetFeatures(WGPUAdapter, WGPUSupportedFeatures* f) { *f = {std::size(kFeatures), kFeatures}; }
WGPUBool wgpuDeviceHasFeature(WGPUDevice, WGPUFeatureName name) {
    for (WGPUFeatureName f : kFeatures)
        if (f == name) return 1;
    return 0;
}
WGPUStatus wgpuAdapterGetInfo(WGPUAdapter, WGPUAdapterInfo* info) {
    *info = WGPU_ADAPTER_INFO_INIT;
    info->device = {"no Dawn in this build", WGPU_STRLEN};
    info->backendType = WGPUBackendType_Null;
    info->adapterType = WGPUAdapterType_CPU;
    return WGPUStatus_Success;
}
WGPUStatus wgpuAdapterGetLimits(WGPUAdapter, WGPULimits* l) { return limits(l); }
WGPUStatus wgpuDeviceGetLimits(WGPUDevice, WGPULimits* l) { return limits(l); }
WGPUFuture wgpuInstanceRequestAdapter(WGPUInstance, const WGPURequestAdapterOptions*, WGPURequestAdapterCallbackInfo c) {
    return later([c] { c.callback(WGPURequestAdapterStatus_Success, make<WGPUAdapter>(), kNone, c.userdata1, c.userdata2); });
}
WGPUFuture wgpuAdapterRequestDevice(WGPUAdapter, const WGPUDeviceDescriptor*, WGPURequestDeviceCallbackInfo c) {
    return later([c] { c.callback(WGPURequestDeviceStatus_Success, make<WGPUDevice>(), kNone, c.userdata1, c.userdata2); });
}
void wgpuInstanceProcessEvents(WGPUInstance) { run_later(); }
WGPUWaitStatus wgpuInstanceWaitAny(WGPUInstance, size_t n, WGPUFutureWaitInfo* futures, uint64_t) {
    run_later();
    for (size_t i = 0; i < n; ++i) futures[i].completed = 1;
    return WGPUWaitStatus_Success;
}
WGPUFuture wgpuQueueOnSubmittedWorkDone(WGPUQueue, WGPUQueueWorkDoneCallbackInfo c) {
    return later([c] { c.callback(WGPUQueueWorkDoneStatus_Success, kNone, c.userdata1, c.userdata2); });
}
WGPUQueue wgpuDeviceGetQueue(WGPUDevice) { return make<WGPUQueue>(); }

// buffers: memory of their own, so what is written to one that is mapped stays there (a read of the GPU's work reads zeros)
WGPUBuffer wgpuDeviceCreateBuffer(WGPUDevice, const WGPUBufferDescriptor* d) {
    auto* o = new Object;
    if (d->mappedAtCreation || (d->usage & (WGPUBufferUsage_MapRead | WGPUBufferUsage_MapWrite))) o->bytes = std::calloc(1, d->size + 16);
    return reinterpret_cast<WGPUBuffer>(o);
}
void* wgpuBufferGetMappedRange(WGPUBuffer b, size_t offset, size_t) {
    return static_cast<uint8_t*>(reinterpret_cast<Object*>(b)->bytes) + offset;
}
const void* wgpuBufferGetConstMappedRange(WGPUBuffer b, size_t offset, size_t size) { return wgpuBufferGetMappedRange(b, offset, size); }
WGPUFuture wgpuBufferMapAsync(WGPUBuffer, WGPUMapMode, size_t, size_t, WGPUBufferMapCallbackInfo c) {
    return later([c] { c.callback(WGPUMapAsyncStatus_Success, kNone, c.userdata1, c.userdata2); });
}

// no surface: this build has no window
WGPUStatus wgpuSurfaceGetCapabilities(WGPUSurface, WGPUAdapter, WGPUSurfaceCapabilities* c) {
    *c = {};
    return WGPUStatus_Error;
}
void wgpuSurfaceGetCurrentTexture(WGPUSurface, WGPUSurfaceTexture* t) { *t = WGPU_SURFACE_TEXTURE_INIT; }
WGPUStatus wgpuSurfacePresent(WGPUSurface) { return WGPUStatus_Error; }

// --- objects
#define FFCC_REFS(T) \
    void wgpu##T##AddRef(WGPU##T p) { add_ref(p); } \
    void wgpu##T##Release(WGPU##T p) { release(p); }
FFCC_REFS(Adapter)
FFCC_REFS(BindGroup)
FFCC_REFS(BindGroupLayout)
FFCC_REFS(Buffer)
FFCC_REFS(CommandBuffer)
FFCC_REFS(CommandEncoder)
FFCC_REFS(ComputePassEncoder)
FFCC_REFS(ComputePipeline)
FFCC_REFS(Device)
FFCC_REFS(Instance)
FFCC_REFS(PipelineLayout)
FFCC_REFS(QuerySet)
FFCC_REFS(Queue)
FFCC_REFS(RenderPassEncoder)
FFCC_REFS(RenderPipeline)
FFCC_REFS(Sampler)
FFCC_REFS(ShaderModule)
FFCC_REFS(Surface)
FFCC_REFS(Texture)
FFCC_REFS(TextureView)
#undef FFCC_REFS

WGPUComputePassEncoder wgpuCommandEncoderBeginComputePass(WGPUCommandEncoder, WGPUComputePassDescriptor const *) { return make<WGPUComputePassEncoder>(); }
WGPURenderPassEncoder wgpuCommandEncoderBeginRenderPass(WGPUCommandEncoder, WGPURenderPassDescriptor const *) { return make<WGPURenderPassEncoder>(); }
WGPUCommandBuffer wgpuCommandEncoderFinish(WGPUCommandEncoder, WGPUCommandBufferDescriptor const *) { return make<WGPUCommandBuffer>(); }
WGPUInstance wgpuCreateInstance(WGPUInstanceDescriptor const *) { return make<WGPUInstance>(); }
WGPUBindGroup wgpuDeviceCreateBindGroup(WGPUDevice, WGPUBindGroupDescriptor const *) { return make<WGPUBindGroup>(); }
WGPUBindGroupLayout wgpuDeviceCreateBindGroupLayout(WGPUDevice, WGPUBindGroupLayoutDescriptor const *) { return make<WGPUBindGroupLayout>(); }
WGPUCommandEncoder wgpuDeviceCreateCommandEncoder(WGPUDevice, WGPUCommandEncoderDescriptor const *) { return make<WGPUCommandEncoder>(); }
WGPUComputePipeline wgpuDeviceCreateComputePipeline(WGPUDevice, WGPUComputePipelineDescriptor const *) { return make<WGPUComputePipeline>(); }
WGPUPipelineLayout wgpuDeviceCreatePipelineLayout(WGPUDevice, WGPUPipelineLayoutDescriptor const *) { return make<WGPUPipelineLayout>(); }
WGPUQuerySet wgpuDeviceCreateQuerySet(WGPUDevice, WGPUQuerySetDescriptor const *) { return make<WGPUQuerySet>(); }
WGPURenderPipeline wgpuDeviceCreateRenderPipeline(WGPUDevice, WGPURenderPipelineDescriptor const *) { return make<WGPURenderPipeline>(); }
WGPUSampler wgpuDeviceCreateSampler(WGPUDevice, WGPUSamplerDescriptor const *) { return make<WGPUSampler>(); }
WGPUShaderModule wgpuDeviceCreateShaderModule(WGPUDevice, WGPUShaderModuleDescriptor const *) { return make<WGPUShaderModule>(); }
WGPUTexture wgpuDeviceCreateTexture(WGPUDevice, WGPUTextureDescriptor const *) { return make<WGPUTexture>(); }
WGPUSurface wgpuInstanceCreateSurface(WGPUInstance, WGPUSurfaceDescriptor const *) { return make<WGPUSurface>(); }
WGPUTextureView wgpuTextureCreateView(WGPUTexture, WGPUTextureViewDescriptor const *) { return make<WGPUTextureView>(); }

// --- nothing to do
void wgpuAdapterInfoFreeMembers(WGPUAdapterInfo) {}
void wgpuBufferDestroy(WGPUBuffer) {}
void wgpuBufferUnmap(WGPUBuffer) {}
void wgpuCommandEncoderCopyBufferToBuffer(WGPUCommandEncoder, WGPUBuffer, uint64_t, WGPUBuffer, uint64_t, uint64_t) {}
void wgpuCommandEncoderCopyBufferToTexture(WGPUCommandEncoder, WGPUTexelCopyBufferInfo const *, WGPUTexelCopyTextureInfo const *, WGPUExtent3D const *) {}
void wgpuCommandEncoderCopyTextureToBuffer(WGPUCommandEncoder, WGPUTexelCopyTextureInfo const *, WGPUTexelCopyBufferInfo const *, WGPUExtent3D const *) {}
void wgpuCommandEncoderCopyTextureToTexture(WGPUCommandEncoder, WGPUTexelCopyTextureInfo const *, WGPUTexelCopyTextureInfo const *, WGPUExtent3D const *) {}
void wgpuCommandEncoderResolveQuerySet(WGPUCommandEncoder, WGPUQuerySet, uint32_t, uint32_t, WGPUBuffer, uint64_t) {}
void wgpuCommandEncoderWriteTimestamp(WGPUCommandEncoder, WGPUQuerySet, uint32_t) {}
void wgpuComputePassEncoderDispatchWorkgroups(WGPUComputePassEncoder, uint32_t, uint32_t, uint32_t) {}
void wgpuComputePassEncoderEnd(WGPUComputePassEncoder) {}
void wgpuComputePassEncoderSetBindGroup(WGPUComputePassEncoder, uint32_t, WGPUBindGroup, size_t, uint32_t const *) {}
void wgpuComputePassEncoderSetPipeline(WGPUComputePassEncoder, WGPUComputePipeline) {}
void wgpuDeviceSetLoggingCallback(WGPUDevice, WGPULoggingCallbackInfo) {}
void wgpuQueueSubmit(WGPUQueue, size_t, WGPUCommandBuffer const *) {}
void wgpuQueueWriteBuffer(WGPUQueue, WGPUBuffer, uint64_t, void const *, size_t) {}
void wgpuQueueWriteTexture(WGPUQueue, WGPUTexelCopyTextureInfo const *, void const *, size_t, WGPUTexelCopyBufferLayout const *, WGPUExtent3D const *) {}
void wgpuRenderPassEncoderDraw(WGPURenderPassEncoder, uint32_t, uint32_t, uint32_t, uint32_t) {}
void wgpuRenderPassEncoderDrawIndexed(WGPURenderPassEncoder, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) {}
void wgpuRenderPassEncoderEnd(WGPURenderPassEncoder) {}
void wgpuRenderPassEncoderPopDebugGroup(WGPURenderPassEncoder) {}
void wgpuRenderPassEncoderPushDebugGroup(WGPURenderPassEncoder, WGPUStringView) {}
void wgpuRenderPassEncoderSetBindGroup(WGPURenderPassEncoder, uint32_t, WGPUBindGroup, size_t, uint32_t const *) {}
void wgpuRenderPassEncoderSetBlendConstant(WGPURenderPassEncoder, WGPUColor const *) {}
void wgpuRenderPassEncoderSetImmediates(WGPURenderPassEncoder, uint32_t, void const *, size_t) {}
void wgpuRenderPassEncoderSetIndexBuffer(WGPURenderPassEncoder, WGPUBuffer, WGPUIndexFormat, uint64_t, uint64_t) {}
void wgpuRenderPassEncoderSetPipeline(WGPURenderPassEncoder, WGPURenderPipeline) {}
void wgpuRenderPassEncoderSetScissorRect(WGPURenderPassEncoder, uint32_t, uint32_t, uint32_t, uint32_t) {}
void wgpuRenderPassEncoderSetVertexBuffer(WGPURenderPassEncoder, uint32_t, WGPUBuffer, uint64_t, uint64_t) {}
void wgpuRenderPassEncoderSetViewport(WGPURenderPassEncoder, float, float, float, float, float, float) {}
void wgpuSupportedFeaturesFreeMembers(WGPUSupportedFeatures) {}
void wgpuSurfaceCapabilitiesFreeMembers(WGPUSurfaceCapabilities) {}
void wgpuSurfaceConfigure(WGPUSurface, WGPUSurfaceConfiguration const *) {}
void wgpuSurfaceUnconfigure(WGPUSurface) {}
}
