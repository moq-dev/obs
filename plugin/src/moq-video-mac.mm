// SPDX-License-Identifier: GPL-2.0-or-later
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "moq-video-mac.h"

struct MoQVideoConverter {
    CIContext *context;
    MoQVideoConverter()
    {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device)
            context = [CIContext contextWithMTLDevice:device options:@{
                kCIContextCacheIntermediates: @NO,
                kCIContextWorkingColorSpace: [NSNull null]
            }];
    }
};

const char *MoQConvertVideo(std::shared_ptr<MoQVideoConverter> &converter, CVPixelBufferRef input, MoQPicture &out)
{
    @autoreleasepool {
        if (!input || !CVPixelBufferGetIOSurface(input))
            return "VideoToolbox frame has no IOSurface";
        if (CVPixelBufferGetWidth(input) != out.width || CVPixelBufferGetHeight(input) != out.height)
            return "VideoToolbox surface dimensions differ";
        if (!converter)
            converter = std::make_shared<MoQVideoConverter>();
        if (!converter->context)
            return "Metal unavailable";

        // OBS imports packed BGRA. Core Image reads the NV12 planes, their strides,
        // range and color attachments, and applies only the source's YCbCr matrix.
        // OBS treats the resulting SDR bytes as already sRGB-encoded, so leave the
        // destination color space unset and disable Core Image's working-space curve.
        NSDictionary *attrs = @{
            (__bridge id) kCVPixelBufferIOSurfacePropertiesKey: @ {},
            (__bridge id) kCVPixelBufferMetalCompatibilityKey: @YES
        };
        CVPixelBufferRef buffer = nullptr;
        if (CVPixelBufferCreate(nullptr, out.width, out.height, kCVPixelFormatType_32BGRA,
                                (__bridge CFDictionaryRef) attrs, &buffer) != kCVReturnSuccess)
            return "BGRA IOSurface allocation failed";
        std::shared_ptr<std::remove_pointer_t<CVPixelBufferRef>> storage(buffer, CVPixelBufferRelease);
        if (!CVPixelBufferGetIOSurface(buffer))
            return "BGRA buffer has no IOSurface";
        CIImage *image = [CIImage imageWithCVPixelBuffer:input];
        CIRenderDestination *destination = [[CIRenderDestination alloc] initWithPixelBuffer:buffer];
        if (!image || !destination)
            return "Core Image surface setup failed";
        CIRenderTask *task = [converter->context startTaskToRender:image toDestination:destination error:nullptr];
        if (![task waitUntilCompletedAndReturnError:nullptr])
            return "Metal color conversion failed";
        out.bgra = std::move(storage);
        return nullptr;
    }
}

MoQVideoTexture::~MoQVideoTexture()
{
    if (texture) {
        obs_enter_graphics();
        gs_texture_destroy(texture);
        obs_leave_graphics();
    }
}

static const char *UploadPicture(const MoQPicture &next, gs_texture_t *&texture)
{
    if (auto *buffer = next.bgra.get()) {
        texture = gs_texture_create_from_iosurface(CVPixelBufferGetIOSurface(buffer));
        if (texture && obs_get_base_effect(gs_texture_is_rect(texture) ? OBS_EFFECT_DEFAULT_RECT : OBS_EFFECT_DEFAULT))
            return nullptr;
        // Preserve the very picture that failed import, including a last frame at EOF.
        gs_texture_destroy(texture);
        texture = nullptr;
        if (CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
            texture = gs_texture_create(next.width, next.height, GS_BGRA, 1, nullptr, GS_DYNAMIC);
            if (texture)
                gs_texture_set_image(texture, static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(buffer)),
                                     static_cast<uint32_t>(CVPixelBufferGetBytesPerRow(buffer)), false);
            CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
        }
        return texture ? "OBS IOSurface import failed" : "OBS IOSurface import and CPU upload failed";
    }
    const uint8_t *data = next.rgba.data();
    texture = gs_texture_create(next.width, next.height, GS_RGBA, 1, &data, 0);
    return texture ? nullptr : "OBS CPU texture upload failed";
}

const char *MoQVideoTexture::Upload(const std::shared_ptr<MoQPicture> &next, uint64_t nextGeneration)
{
    // A blank may have been followed by a new picture between renders.
    if (generation != nextGeneration || !next) {
        gs_texture_destroy(texture);
        texture = nullptr;
        picture.reset();
        generation = nextGeneration;
    }
    if (next == picture)
        return nullptr;

    // Commit only a drawable upload. A failed last frame can be retried on
    // the next render, with the previous texture still available meanwhile.
    gs_texture_t *uploaded = nullptr;
    const char *error = UploadPicture(*next, uploaded);
    if (uploaded) {
        gs_texture_destroy(texture);
        texture = uploaded;
        picture = next;
    }
    return error;
}

void MoQVideoTexture::Draw() const
{
    if (!texture)
        return;
    const bool rect = gs_texture_is_rect(texture);
    auto *effect = obs_get_base_effect(rect ? OBS_EFFECT_DEFAULT_RECT : OBS_EFFECT_DEFAULT);
    if (!effect)
        return;
    const bool previous = gs_framebuffer_srgb_enabled();
    const bool linear = gs_get_linear_srgb();
    gs_enable_framebuffer_srgb(linear);
    auto *image = gs_effect_get_param_by_name(effect, "image");
    if (linear && !rect)
        gs_effect_set_texture_srgb(image, texture);
    else
        gs_effect_set_texture(image, texture);
    while (gs_effect_loop(effect, rect && linear ? "DrawSrgbDecompress" : "Draw"))
        gs_draw_sprite(texture, 0, 0, 0);
    gs_enable_framebuffer_srgb(previous);
}
