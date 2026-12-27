// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <obs.h>
#include <CoreVideo/CoreVideo.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

// The graphics source and OBS audio output use the same monotonic clock. Keeping
// this small mapping beside the macOS renderer makes the video-first case
// testable without constructing an OBS graphics context.
struct MoQPlayout {
	using Clock = std::chrono::steady_clock;
	struct Anchor {
		uint64_t pts;
		Clock::time_point when;
		uint64_t wall;
	};

	std::optional<Anchor> anchor;

	void reset() { anchor.reset(); }

	void blank_video(bool audio_active)
	{
		if (!audio_active)
			reset();
	}

	void anchor_at(uint64_t pts, Clock::time_point when, std::optional<uint64_t> wall = {})
	{
		const auto clock_wall = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(when.time_since_epoch()).count());
		anchor.emplace(Anchor{pts, when, wall.value_or(clock_wall)});
	}

	uint64_t wall_pts(uint64_t pts) const
	{
		if (pts >= anchor->pts)
			return anchor->wall + std::min(pts - anchor->pts, UINT64_MAX - anchor->wall);
		return anchor->wall - std::min(anchor->pts - pts, anchor->wall);
	}
};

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
