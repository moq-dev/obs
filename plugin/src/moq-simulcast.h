// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "moq-encoder-rate.h"

#include <obs-data.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// A scaled simulcast layer below the full-size encoder, which is layer 0.
struct MoQSimulcastLayer {
	// The output's video encoder slot, and how many steps below full rate the layer sits.
	size_t slot;
	int rung;
	uint32_t width;
	uint32_t height;
};

// The scaled layers OBS's WHIP simulcast (frontend/utility/WHIPSimulcastEncoders.hpp)
// creates for `total` layers of a `width`x`height` output: layer i of total-1..1 is
// i/total of the output size, rounded down to even, attached at the next slot.
inline std::vector<MoQSimulcastLayer> SimulcastLadder(long long total, uint32_t width, uint32_t height)
{
	std::vector<MoQSimulcastLayer> layers;
	if (total <= 1)
		return layers;
	const uint32_t widthStep = width / (uint32_t)total;
	const uint32_t heightStep = height / (uint32_t)total;
	for (long long i = total - 1; i > 0; i--) {
		uint32_t w = widthStep * (uint32_t)i;
		uint32_t h = heightStep * (uint32_t)i;
		layers.push_back({layers.size() + 1, (int)(total - i), w - w % 2, h - h % 2});
	}
	return layers;
}

// Lower `key` by `rung` steps of a `total`-th of itself, as OBS steps simulcast bitrates.
inline void SimulcastStepRate(obs_data_t *settings, const char *key, int rung, long long total)
{
	const long long kbps = obs_data_get_int(settings, key);
	if (kbps > 0)
		obs_data_set_int(settings, key, kbps - rung * (kbps / total));
}

// Rewrite a copy of the full-size encoder's settings for `layer`. OBS steps only "bitrate";
// the encoder's peak steps too, so a capped VBR layer is not priced at the full-size cap,
// and an average held beside the peak stays at or below it.
inline void SimulcastLayerRate(const std::string &id, obs_data_t *settings, const MoQSimulcastLayer &layer,
			       long long total)
{
	const MoQPeak peak = EncoderPeak(id, settings);
	SimulcastStepRate(settings, "bitrate", layer.rung, total);
	if (!peak.key || strcmp(peak.key, "bitrate") == 0)
		return;
	SimulcastStepRate(settings, peak.key, layer.rung, total);
	if (peak.average_kbps > 0)
		obs_data_set_int(settings, "bitrate",
				 std::min(obs_data_get_int(settings, "bitrate"), obs_data_get_int(settings, peak.key)));
}
