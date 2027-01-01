// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <obs.h>
#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
#else
// Only ever a pointer outside the macOS renderer, so the portable tests need no CoreVideo.
typedef struct __CVBuffer *CVPixelBufferRef;
#endif
#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

// Each picture owns its storage. The render thread never borrows a VideoToolbox
// pool slot. An imported texture only ever sees immutable, single-use storage.
struct MoQPicture {
	uint32_t width, height;
	std::vector<uint8_t> rgba;
	std::shared_ptr<std::remove_pointer_t<CVPixelBufferRef>> bgra;
};

struct MoQVideoConverter;
// On the source worker, with the decoder frame held until the Metal task completes.
const char *MoQConvertVideo(std::shared_ptr<MoQVideoConverter> &converter, CVPixelBufferRef input, MoQPicture &out);

// Used exclusively under OBS graphics ownership. Destruction follows worker shutdown.
struct MoQVideoTexture {
	~MoQVideoTexture();
	const char *Upload(const std::shared_ptr<MoQPicture> &next, uint64_t generation);
	void Draw() const;

	std::shared_ptr<MoQPicture> picture;
	uint64_t generation = 0;
	gs_texture_t *texture = nullptr;
};
