// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real CoreVideo storage and upload code without an OBS graphics device.
#ifdef __APPLE__
#include "moq-video-mac.h"
#include <array>
#include <cassert>
#include <cstring>

namespace {
int imports, draws, live;
bool refuse, refuseCPU;
const uint8_t *expected;
uint32_t stride;
CVPixelBufferRef makeBuffer(size_t width, size_t height, OSType format)
{
	const void *key = kCVPixelBufferIOSurfacePropertiesKey;
	const void *value = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
					       &kCFTypeDictionaryValueCallBacks);
	auto attrs = CFDictionaryCreate(nullptr, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
					&kCFTypeDictionaryValueCallBacks);
	CVPixelBufferRef buffer = nullptr;
	assert(CVPixelBufferCreate(nullptr, width, height, format, attrs, &buffer) == kCVReturnSuccess);
	CFRelease(attrs);
	CFRelease(value);
	return buffer;
}

std::array<uint8_t, 4> convertNV12(CFStringRef matrix, OSType format, CFStringRef primaries = nullptr,
				   CFStringRef transfer = nullptr)
{
	auto input = makeBuffer(4, 4, format);
	assert(CVPixelBufferLockBaseAddress(input, 0) == kCVReturnSuccess);
	for (size_t plane = 0; plane < 2; ++plane) {
		auto *row = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(input, plane));
		for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(input, plane); ++y) {
			for (size_t x = 0; x < 4; x += 2) {
				row[x] = plane ? 90 : 128;
				row[x + 1] = plane ? 240 : 128;
			}
			row += CVPixelBufferGetBytesPerRowOfPlane(input, plane);
		}
	}
	CVPixelBufferUnlockBaseAddress(input, 0);
	CVBufferSetAttachment(input, kCVImageBufferYCbCrMatrixKey, matrix, kCVAttachmentMode_ShouldPropagate);
	if (primaries)
		CVBufferSetAttachment(input, kCVImageBufferColorPrimariesKey, primaries,
				      kCVAttachmentMode_ShouldPropagate);
	if (transfer)
		CVBufferSetAttachment(input, kCVImageBufferTransferFunctionKey, transfer,
				      kCVAttachmentMode_ShouldPropagate);
	std::shared_ptr<MoQVideoConverter> converter;
	MoQPicture picture{4, 4, {}, {}};
	assert(!MoQConvertVideo(converter, input, picture));
	CVPixelBufferRelease(input);
	assert(picture.bgra);
	assert(CVPixelBufferLockBaseAddress(picture.bgra.get(), kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
	const auto *pixel = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(picture.bgra.get()));
	std::array<uint8_t, 4> result{pixel[0], pixel[1], pixel[2], pixel[3]};
	CVPixelBufferUnlockBaseAddress(picture.bgra.get(), kCVPixelBufferLock_ReadOnly);
	return result;
}

gs_texture_t *makeTexture()
{
	assert(live < 2);
	++live;
	return reinterpret_cast<gs_texture_t *>(&live);
}
} // namespace

extern "C" {
void obs_enter_graphics() {}
void obs_leave_graphics() {}
gs_texture_t *gs_texture_create_from_iosurface(void *surface)
{
	assert(surface);
	++imports;
	return refuse ? nullptr : makeTexture();
}
gs_texture_t *gs_texture_create(uint32_t width, uint32_t height, gs_color_format format, uint32_t, const uint8_t **data,
				uint32_t)
{
	assert(width == 66 && height == 34);
	if (format == GS_RGBA)
		assert(data && *data == expected);
	else
		assert(format == GS_BGRA && !data);
	return refuseCPU ? nullptr : makeTexture();
}
void gs_texture_set_image(gs_texture_t *, const uint8_t *data, uint32_t linesize, bool flip)
{
	assert(linesize == stride && data[linesize] == 42 && !flip);
}
void gs_texture_destroy(gs_texture_t *texture)
{
	if (texture) {
		assert(live == 1 || live == 2);
		--live;
	}
}
bool gs_texture_is_rect(const gs_texture_t *)
{
	return false;
}
gs_effect_t *obs_get_base_effect(obs_base_effect)
{
	return reinterpret_cast<gs_effect_t *>(&draws);
}
bool gs_framebuffer_srgb_enabled()
{
	return false;
}
bool gs_get_linear_srgb()
{
	return false;
}
void gs_enable_framebuffer_srgb(bool) {}
gs_eparam_t *gs_effect_get_param_by_name(const gs_effect_t *, const char *)
{
	return nullptr;
}
void gs_effect_set_texture_srgb(gs_eparam_t *, gs_texture_t *) {}
void gs_effect_set_texture(gs_eparam_t *, gs_texture_t *) {}
bool gs_effect_loop(gs_effect_t *, const char *)
{
	static bool pass;
	return pass = !pass;
}
void gs_draw_sprite(gs_texture_t *, uint32_t, uint32_t, uint32_t)
{
	assert(live == 1);
	++draws;
}
}

int main()
{
	// A video-first join must place a later audio packet on the same monotonic
	// clock instead of letting libobs anchor audio at its arrival time.
	{
		MoQPlayout playout;
		const auto video_when = MoQPlayout::Clock::now();
		playout.anchor_at(1'000'000'000, video_when);
		const auto mapped = playout.wall_pts(1'500'000'000);
		const auto expected = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
								    video_when.time_since_epoch())
								    .count()) +
				      500'000'000;
		assert(mapped == expected);
		playout.blank_video(true);
		assert(playout.wall_pts(1'500'000'000) == expected);
		playout.blank_video(false);
		assert(!playout.anchor);
	}
	// BT.601 and BT.709 equations for Y=128, Cb=90, Cr=240.
	// Allow one code value for the GPU's rounding of 8-bit components.
	auto check = [](std::array<uint8_t, 4> actual, std::array<uint8_t, 4> reference) {
		for (size_t i = 0; i < 4; ++i)
			assert(std::abs(int(actual[i]) - reference[i]) <= 1);
	};
	const auto limited = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	const auto full = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
	check(convertNV12(kCVImageBufferYCbCrMatrix_ITU_R_601_4, limited), {54, 54, 255, 255});
	check(convertNV12(kCVImageBufferYCbCrMatrix_ITU_R_709_2, limited), {50, 79, 255, 255});
	check(convertNV12(kCVImageBufferYCbCrMatrix_ITU_R_709_2, full), {57, 83, 255, 255});
	// Non-default HDR metadata stays attached to the source NV12 buffer while the
	// working-space-disabled conversion applies the BT.2020 matrix and range only.
	check(convertNV12(kCVImageBufferYCbCrMatrix_ITU_R_2020, limited, kCVImageBufferColorPrimaries_ITU_R_2020,
			  kCVImageBufferTransferFunction_ITU_R_2020),
	      {49, 65, 255, 255});
	auto frame = std::make_shared<MoQPicture>();
	frame->width = 66;
	frame->height = 34;
	auto buffer = makeBuffer(frame->width, frame->height, kCVPixelFormatType_32BGRA);
	frame->bgra.reset(buffer, CVPixelBufferRelease);
	assert(CVPixelBufferLockBaseAddress(buffer, 0) == kCVReturnSuccess);
	stride = static_cast<uint32_t>(CVPixelBufferGetBytesPerRow(buffer));
	static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(buffer))[stride] = 42;
	CVPixelBufferUnlockBaseAddress(buffer, 0);

	MoQVideoTexture texture;
	assert(!texture.Upload(frame, 0));
	texture.Draw();
	assert(!texture.Upload(frame, 0) && imports == 1);
	auto next = std::make_shared<MoQPicture>(*frame);
	refuse = true;
	refuseCPU = true;
	const char *failed = texture.Upload(next, 0);
	assert(failed && strstr(failed, "CPU upload failed"));
	texture.Draw();
	assert(draws == 2 && live == 1 && texture.picture == frame);
	refuseCPU = false;
	const char *error = texture.Upload(next, 0);
	assert(error && strstr(error, "IOSurface import failed") && imports == 3);
	texture.Draw();
	auto cpu = std::make_shared<MoQPicture>();
	cpu->width = frame->width;
	cpu->height = frame->height;
	cpu->rgba.resize(cpu->width * cpu->height * 4);
	expected = cpu->rgba.data();
	assert(!texture.Upload(cpu, 0));
	texture.Draw();
	// A missed blank must still discard the old stream on a failed upload.
	refuseCPU = true;
	assert(texture.Upload(next, 1));
	texture.Draw();
	assert(!live && draws == 4);
	assert(!texture.Upload(nullptr, 1));
	texture.Draw();
	assert(imports == 4 && draws == 4 && !live);
}
#endif
