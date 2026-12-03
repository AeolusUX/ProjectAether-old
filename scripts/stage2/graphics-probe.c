#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

enum { width = 480, height = 272, duration_ms = 1800 };

static int failure(const char *step)
{
    fprintf(stderr, "%s: %s\n", step, SDL_GetError());
    return 1;
}

static bool quit_requested(void)
{
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_KEY_DOWN)
            return true;
    }
    return false;
}

static int test_vulkan(bool device_only)
{
    SDL_GPUDevice *device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, "vulkan");
    if (!device)
        return failure("Vulkan SDL_CreateGPUDevice");
    printf("gpu_driver=%s\n", SDL_GetGPUDeviceDriver(device));
    if (device_only) {
        SDL_DestroyGPUDevice(device);
        return 0;
    }

    int result = 1;
    SDL_Window *window = SDL_CreateWindow("GoW Vulkan test", width, height, SDL_WINDOW_FULLSCREEN);
    bool claimed = false;
    SDL_GPUTexture *color = NULL, *depth = NULL;
    if (!window) {
        failure("Vulkan window");
        goto done;
    }
    claimed = SDL_ClaimWindowForGPUDevice(device, window);
    if (!claimed) {
        failure("Vulkan claim window");
        goto done;
    }
    SDL_GPUTextureCreateInfo texture = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = width, .height = height, .layer_count_or_depth = 1, .num_levels = 1
    };
    color = SDL_CreateGPUTexture(device, &texture);
    texture.format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    texture.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    depth = SDL_CreateGPUTexture(device, &texture);
    if (!color || !depth) {
        failure("Vulkan color/depth-stencil allocation");
        goto done;
    }
    const SDL_GPUColorTargetInfo target = {
        .texture = color, .clear_color = {0.05f, 0.65f, 0.2f, 1.0f},
        .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE
    };
    const SDL_GPUDepthStencilTargetInfo depth_target = {
        .texture = depth, .clear_depth = 1.0f,
        .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_DONT_CARE,
        .stencil_load_op = SDL_GPU_LOADOP_CLEAR, .stencil_store_op = SDL_GPU_STOREOP_DONT_CARE
    };
    const Uint64 end = SDL_GetTicks() + duration_ms;
    unsigned frames = 0;
    while (SDL_GetTicks() < end && !quit_requested()) {
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
        if (!commands) {
            failure("Vulkan command buffer");
            goto done;
        }
        SDL_GPUTexture *swap = NULL;
        Uint32 w = 0, h = 0;
        if (!SDL_WaitAndAcquireGPUSwapchainTexture(commands, window, &swap, &w, &h)) {
            failure("Vulkan swapchain");
            SDL_CancelGPUCommandBuffer(commands);
            goto done;
        }
        if (swap) {
            SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, &depth_target);
            if (!pass) {
                failure("Vulkan render pass");
                SDL_SubmitGPUCommandBuffer(commands);
                goto done;
            }
            SDL_EndGPURenderPass(pass);
            const SDL_GPUBlitInfo blit = {
                .source = { .texture = color, .w = width, .h = height },
                .destination = { .texture = swap, .w = w, .h = h },
                .load_op = SDL_GPU_LOADOP_DONT_CARE, .filter = SDL_GPU_FILTER_NEAREST
            };
            SDL_BlitGPUTexture(commands, &blit);
        }
        if (!SDL_SubmitGPUCommandBuffer(commands)) {
            failure("Vulkan submit");
            goto done;
        }
        if (swap)
            ++frames;
        SDL_Delay(12);
    }
    if (!SDL_WaitForGPUIdle(device)) {
        failure("Vulkan wait idle");
        goto done;
    }
    printf("vulkan_frames_submitted=%u\n", frames);
    result = frames ? 0 : 1;
done:
    if (color) SDL_ReleaseGPUTexture(device, color);
    if (depth) SDL_ReleaseGPUTexture(device, depth);
    if (claimed) SDL_ReleaseWindowFromGPUDevice(device, window);
    if (window) SDL_DestroyWindow(window);
    SDL_DestroyGPUDevice(device);
    return result;
}

static int test_gles(void)
{
    SDL_Window *window = SDL_CreateWindow("GoW GLES test", width, height, SDL_WINDOW_FULLSCREEN);
    if (!window)
        return failure("GLES window");
    int result = 1;
    SDL_Renderer *renderer = SDL_CreateRenderer(window, "opengles2");
    if (!renderer) {
        failure("GLES renderer");
        goto done;
    }
    const Uint64 end = SDL_GetTicks() + duration_ms;
    unsigned frames = 0;
    while (SDL_GetTicks() < end && !quit_requested()) {
        if (!SDL_SetRenderDrawColor(renderer, 18, 105, 220, 255)
            || !SDL_RenderClear(renderer) || !SDL_RenderPresent(renderer)) {
            failure("GLES clear/present");
            goto done;
        }
        if (++frames == 1) {
            typedef const unsigned char *(SDLCALL *GetString)(unsigned int);
            GetString get_string = (GetString)SDL_GL_GetProcAddress("glGetString");
            printf("sdl_renderer=%s\n", SDL_GetRendererName(renderer));
            if (get_string) {
                const unsigned char *name = get_string(0x1F01); /* GL_RENDERER */
                const unsigned char *version = get_string(0x1F02); /* GL_VERSION */
                printf("gl_renderer=%s\ngl_version=%s\n",
                       name ? (const char *)name : "unknown",
                       version ? (const char *)version : "unknown");
            }
        }
        SDL_Delay(12);
    }
    printf("gles_frames_presented=%u\n", frames);
    result = frames ? 0 : 1;
done:
    if (renderer) SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    return result;
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "vulkan") && strcmp(argv[1], "gles")
                     && strcmp(argv[1], "vulkan-device"))) {
        fprintf(stderr, "usage: %s vulkan|gles|vulkan-device\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    bool device_only = strcmp(argv[1], "vulkan-device") == 0;
    if (!SDL_Init(device_only ? 0 : SDL_INIT_VIDEO))
        return failure("SDL_Init");
    const char *video = SDL_GetCurrentVideoDriver();
    printf("SDL_version=%d video_driver=%s test=%s\n",
           SDL_GetVersion(), video ? video : "none", argv[1]);
    int result = strcmp(argv[1], "gles") == 0 ? test_gles() : test_vulkan(device_only);
    SDL_Quit();
    return result;
}
