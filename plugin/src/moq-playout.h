// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

// Match libobs's strict MAX_TS_VAR check for out-of-bounds timestamps (nanoseconds).
// https://github.com/obsproject/obs-studio/blob/33.0.3/libobs/obs-source.c#L1621-L1635
static constexpr uint64_t kObsTimestampVariance = 2'000'000'000;

// Maps output timestamps to the monotonic clock that the graphics source and OBS
// audio share. While audio plays it owns the clock, which moves only for a timeline
// discontinuity or audio that is itself out of bounds: a picture that is merely late
// or early adjusts video alone.
struct MoQPlayout {
	using Clock = std::chrono::steady_clock;
	struct Anchor {
		uint64_t pts;
		Clock::time_point when;
		uint64_t wall;
	};

	// The clock both kinds share, which every audio timestamp maps through.
	std::optional<Anchor> anchor;
	// Paces pictures too far ahead of the audio to wait for, until they line up again.
	std::optional<Anchor> video;

	void reset()
	{
		anchor.reset();
		video.reset();
	}

	void blank_video(bool audio_active)
	{
		video.reset();
		if (!audio_active)
			reset();
	}

	// Starts both kinds over from `pts`, where `wall` is the OBS clock at `when`.
	void anchor_at(uint64_t pts, Clock::time_point when, uint64_t wall)
	{
		anchor.emplace(Anchor{pts, when, wall});
		video.reset();
	}

	uint64_t wall_pts(uint64_t pts) const
	{
		if (pts >= anchor->pts)
			return anchor->wall + std::min(pts - anchor->pts, UINT64_MAX - anchor->wall);
		return anchor->wall - std::min(anchor->pts - pts, anchor->wall);
	}

	// Whether audio falls too far from now for OBS to play it, as when its publisher
	// stalled and resumed where it left off.
	bool audio_adrift(uint64_t pts, Clock::time_point now) const { return !bounded(lead(*anchor, pts, now)); }

	// How long to hold a picture, or zero to show it now. Like libobs, one out of
	// bounds is a discontinuity rather than a wait on a peer's timestamp. While audio
	// plays, a late picture shows at once and catches up, and an early one gets a
	// clock of its own. Otherwise both kinds follow the picture, so audio that joins
	// later still lines up with it.
	std::chrono::nanoseconds schedule_video(uint64_t pts, Clock::time_point now, uint64_t wall, bool audio_active)
	{
		constexpr std::chrono::nanoseconds zero{0};
		if (audio_active) {
			const auto hold = lead(*anchor, pts, now);
			if (hold <= kBound) {
				video.reset();
				return std::max(hold, zero);
			}
		} else if (video) {
			anchor = std::exchange(video, std::nullopt);
		}
		auto &clock = audio_active ? video : anchor;
		if (clock) {
			const auto hold = lead(*clock, pts, now);
			if (bounded(hold))
				return std::max(hold, zero);
		}
		clock.emplace(Anchor{pts, now, wall});
		return zero;
	}

private:
	static constexpr std::chrono::nanoseconds kBound{kObsTimestampVariance};
	static bool bounded(std::chrono::nanoseconds lead) { return lead >= -kBound && lead <= kBound; }

	// How far ahead of `now` a timestamp falls due, negative once it is late.
	static std::chrono::nanoseconds lead(const Anchor &anchor, uint64_t pts, Clock::time_point now)
	{
		// Half the range leaves room to subtract the time elapsed.
		const auto span = [](uint64_t ns) {
			return static_cast<int64_t>(std::min<uint64_t>(ns, INT64_MAX / 2));
		};
		const int64_t media = pts >= anchor.pts ? span(pts - anchor.pts) : -span(anchor.pts - pts);
		return std::chrono::nanoseconds(media) -
		       std::chrono::duration_cast<std::chrono::nanoseconds>(now - anchor.when);
	}
};
