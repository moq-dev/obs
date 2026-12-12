// SPDX-License-Identifier: GPL-2.0-or-later
#include "moq-simulcast.h"

#include <cassert>
#include <cstdio>
#include <map>
#include <variant>

struct obs_data {
	std::map<std::string, std::variant<std::string, long long>> values;
};

const char *obs_data_get_string(obs_data_t *data, const char *key)
{
	auto entry = data->values.find(key);
	return entry == data->values.end() ? "" : std::get<std::string>(entry->second).c_str();
}
long long obs_data_get_int(obs_data_t *data, const char *key)
{
	auto entry = data->values.find(key);
	return entry == data->values.end() ? 0 : std::get<long long>(entry->second);
}
void obs_data_set_int(obs_data_t *data, const char *key, long long value)
{
	data->values[key] = value;
}

// Each layer's settings, from a fresh copy of the full-size encoder's.
static std::vector<obs_data_t> Layers(const std::string &id, const obs_data_t &full, long long total)
{
	std::vector<obs_data_t> out;
	for (const auto &layer : SimulcastLadder(total, 1920, 1080)) {
		obs_data_t copy = full;
		SimulcastLayerRate(id, &copy, layer, total);
		out.push_back(copy);
	}
	return out;
}

int main()
{
	// One layer, or a profile that never set the count, is the full-size encoder alone.
	assert(SimulcastLadder(0, 1920, 1080).empty());
	assert(SimulcastLadder(1, 1920, 1080).empty());

	// OBS's ladder: layer i of total-1..1 is i/total of the output, rounded down to
	// even, in the next encoder slot.
	auto three = SimulcastLadder(3, 1920, 1080);
	assert(three.size() == 2);
	assert(three[0].slot == 1 && three[0].rung == 1 && three[0].width == 1280 && three[0].height == 720);
	assert(three[1].slot == 2 && three[1].rung == 2 && three[1].width == 640 && three[1].height == 360);
	auto four = SimulcastLadder(4, 1280, 720);
	assert(four.size() == 3);
	assert(four[0].width == 960 && four[0].height == 540);
	assert(four[1].width == 640 && four[1].height == 360);
	assert(four[2].width == 320 && four[2].height == 180);
	// Odd steps round down to even.
	auto odd = SimulcastLadder(2, 1366, 766);
	assert(odd.size() == 1 && odd[0].width == 682 && odd[0].height == 382);

	// CBR steps its bitrate the way OBS does: 6000 over three layers is 4000 and 2000.
	obs_data_t cbr;
	obs_data_set_int(&cbr, "bitrate", 6000);
	cbr.values["rate_control"] = std::string("CBR");
	auto cbrLayers = Layers("obs_x264", cbr, 3);
	assert(obs_data_get_int(&cbrLayers[0], "bitrate") == 4000);
	assert(obs_data_get_int(&cbrLayers[1], "bitrate") == 2000);
	assert(obs_data_get_int(&cbr, "bitrate") == 6000);

	// NVENC's constant quality holds its cap in max_bitrate, which steps too, so the
	// layer is priced at its own cap rather than the full-size encoder's.
	obs_data_t cq;
	cq.values["rate_control"] = std::string("CQVBR");
	obs_data_set_int(&cq, "max_bitrate", 9000);
	auto cqLayers = Layers("obs_nvenc_h264_tex", cq, 3);
	assert(obs_data_get_int(&cqLayers[0], "max_bitrate") == 6000);
	assert(obs_data_get_int(&cqLayers[1], "max_bitrate") == 3000);
	assert(EncoderPeak("obs_nvenc_h264_tex", &cqLayers[1]).kbps == 3000);

	// NVENC's plain VBR steps its average with its peak and never lets it pass the peak.
	obs_data_t vbr;
	vbr.values["rate_control"] = std::string("VBR");
	obs_data_set_int(&vbr, "bitrate", 8999);
	obs_data_set_int(&vbr, "max_bitrate", 9000);
	auto vbrLayers = Layers("obs_nvenc_h264_tex", vbr, 4);
	assert(obs_data_get_int(&vbrLayers[0], "max_bitrate") == 6750);
	assert(obs_data_get_int(&vbrLayers[0], "bitrate") == 6750);
	// Stepped alone, 8999 - 3 * 2249 = 2252 would pass the 2250 peak.
	assert(obs_data_get_int(&vbrLayers[2], "max_bitrate") == 2250);
	assert(obs_data_get_int(&vbrLayers[2], "bitrate") == 2250);

	printf("simulcast ladder matches OBS and steps each layer's peak: ok\n");
	return 0;
}
