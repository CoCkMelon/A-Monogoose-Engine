/* tools/web_gpu_check_main.c - W1 of the WebGPU pivot (#241).
 *
 * OUR toolchain links SDLop's WebGPU bridge and renders through it in
 * the app_web.c bootstrap shape (SDL_MAIN_USE_CALLBACKS over the
 * sdlop_web_entry/sdlop_web_frame bridge). The wiring proof, before the
 * renderer: instance -> adapter -> device -> surface -> pipeline ->
 * a clear-and-draw per frame -> submit -> present, exactly the path a
 * WebGPU render backend of ours will walk.
 *
 * Substrate: SodoMita/SDLop PR #28 ("Add browser WebGPU support") - the
 * full standard WebGPU C API (<webgpu/webgpu.h>) forwarded to the
 * browser's navigator.gpu by web/webgpu.mjs, plus SDL_Window <->
 * WGPUSurface glue. Modelled on its examples/webgpu_triangle.c (zlib,
 * SDLop) - the API patterns are that example's; the shape (exports,
 * frame budget, failure reporting) is this repo's gate style.
 *
 * Built as a wasi reactor; tools/web_gpu_check_run.mjs drives it under
 * node against a deliberately small navigator.gpu mock (the SDLop mock
 * runner's shape), asserting the probe's own exports. */
#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>
#include <SDL3/SDLop_webgpu.h>

static SDL_Window *window;
static WGPUInstance instance;
static WGPUAdapter adapter;
static WGPUDevice device;
static WGPUQueue queue;
static WGPUSurface surface;
static WGPURenderPipeline pipeline;
static WGPUTextureFormat surface_format;
static int ready, failed, frames, idle;

static void SDLCALL on_device(WGPURequestDeviceStatus status, WGPUDevice result,
                              WGPUStringView message, void *u1, void *u2) {
    (void)u1; (void)u2;
    if (status != WGPURequestDeviceStatus_Success || !result) {
        SDL_Log("gpu check: device request failed: %.*s", (int)message.length,
                message.data ? message.data : "");
        failed = 1;
        return;
    }
    device = result;
    queue = wgpuDeviceGetQueue(device);
    surface = SDLop_WebGPUCreateSurface(window, instance);
    if (!surface) {
        SDL_Log("gpu check: no surface: %s", SDL_GetError());
        failed = 1;
        return;
    }
    surface_format = SDLop_WebGPUGetPreferredCanvasFormat();
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.device = device;
    config.format = surface_format;
    config.usage = WGPUTextureUsage_RenderAttachment;
    config.width = 320;
    config.height = 240;
    wgpuSurfaceConfigure(surface, &config);

    static const char shader_code[] =
        "@vertex fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {"
        "  var p = array<vec2f, 3>(vec2f(0.0, 0.65), vec2f(-0.65, -0.55), vec2f(0.65, -0.55));"
        "  return vec4f(p[i], 0.0, 1.0);"
        "}"
        "@fragment fn fs_main() -> @location(0) vec4f { return vec4f(0.9, 0.4, 0.1, 1.0); }";
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = (WGPUStringView){ shader_code, sizeof(shader_code) - 1 };
    WGPUShaderModuleDescriptor shader_desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    shader_desc.nextInChain = &wgsl.chain;
    WGPUShaderModule shader = wgpuDeviceCreateShaderModule(device, &shader_desc);
    if (!shader) {
        SDL_Log("gpu check: no shader module");
        failed = 1;
        return;
    }
    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = surface_format;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = shader;
    fragment.entryPoint = (WGPUStringView){ "fs_main", WGPU_STRLEN };
    fragment.targetCount = 1;
    fragment.targets = &target;
    WGPURenderPipelineDescriptor pipeline_desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pipeline_desc.vertex.module = shader;
    pipeline_desc.vertex.entryPoint = (WGPUStringView){ "vs_main", WGPU_STRLEN };
    pipeline_desc.fragment = &fragment;
    pipeline = wgpuDeviceCreateRenderPipeline(device, &pipeline_desc);
    wgpuShaderModuleRelease(shader);
    if (!pipeline) {
        SDL_Log("gpu check: no render pipeline");
        failed = 1;
        return;
    }
    ready = 1;
}

static void SDLCALL on_adapter(WGPURequestAdapterStatus status, WGPUAdapter result,
                               WGPUStringView message, void *u1, void *u2) {
    (void)u1; (void)u2;
    if (status != WGPURequestAdapterStatus_Success || !result) {
        SDL_Log("gpu check: adapter request failed: %.*s", (int)message.length,
                message.data ? message.data : "");
        failed = 1;
        return;
    }
    adapter = result;
    WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
    WGPURequestDeviceCallbackInfo cb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_device;
    (void)wgpuAdapterRequestDevice(adapter, &desc, cb);
}

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv) {
    (void)appstate; (void)argc; (void)argv;
    if (!SDLop_WebGPUAvailable()) {
        SDL_Log("gpu check: no navigator.gpu");
        return SDL_APP_FAILURE;
    }
    if (!SDL_Init(SDL_INIT_VIDEO))
        return SDL_APP_FAILURE;
    window = SDL_CreateWindow("ame gpu check", 320, 240, 0);
    if (!window)
        return SDL_APP_FAILURE;
    instance = wgpuCreateInstance(NULL);
    if (!instance)
        return SDL_APP_FAILURE;
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    WGPURequestAdapterCallbackInfo cb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_adapter;
    (void)wgpuInstanceRequestAdapter(instance, &options, cb);
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate) {
    (void)appstate;
    if (failed)
        return SDL_APP_FAILURE;
    if (!ready) {
        /* the async chain resolves through the host's event pump */
        if (instance)
            wgpuInstanceProcessEvents(instance);
        if (++idle > 300) {
            SDL_Log("gpu check: the adapter/device chain never resolved");
            return SDL_APP_FAILURE;
        }
        return SDL_APP_CONTINUE;
    }
    WGPUSurfaceTexture current = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(surface, &current);
    if (!current.texture ||
        (current.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
         current.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal))
        return SDL_APP_CONTINUE;
    WGPUTextureView view = wgpuTextureCreateView(current.texture, NULL);
    WGPURenderPassColorAttachment attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    attachment.view = view;
    attachment.loadOp = WGPULoadOp_Clear;
    attachment.storeOp = WGPUStoreOp_Store;
    attachment.clearValue = (WGPUColor){ 0.025, 0.035, 0.08, 1.0 };
    WGPURenderPassDescriptor pass_desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    pass_desc.colorAttachmentCount = 1;
    pass_desc.colorAttachments = &attachment;
    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
    WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &pass_desc);
    wgpuRenderPassEncoderSetPipeline(pass, pipeline);
    wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(pass);
    WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
    wgpuQueueSubmit(queue, 1, &commands);
    (void)wgpuSurfacePresent(surface);
    ++frames;
    wgpuCommandBufferRelease(commands);
    wgpuRenderPassEncoderRelease(pass);
    wgpuCommandEncoderRelease(encoder);
    wgpuTextureViewRelease(view);
    wgpuTextureRelease(current.texture);
    return frames >= 25 ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event) {
    (void)appstate;
    return event->type == SDL_EVENT_QUIT ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

/* the gate reads these (exported by the link line, not by attribute) */
int ame_gpu_ready(void) { return ready; }
int ame_gpu_failed(void) { return failed; }
int ame_gpu_frames(void) { return frames; }

void SDL_AppQuit(void *appstate, SDL_AppResult result) {
    (void)appstate; (void)result;
    if (pipeline) wgpuRenderPipelineRelease(pipeline);
    if (surface) wgpuSurfaceRelease(surface);
    if (queue) wgpuQueueRelease(queue);
    if (device) wgpuDeviceRelease(device);
    if (adapter) wgpuAdapterRelease(adapter);
    if (instance) wgpuInstanceRelease(instance);
    if (window) SDL_DestroyWindow(window);
    SDL_Quit();
}
