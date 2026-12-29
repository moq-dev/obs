// SPDX-License-Identifier: GPL-2.0-or-later
#include "moq-service.h"

#include "moq-guard.h"
#include "moq-url.h"

#include <moq/moq.hpp>

#ifdef MOQ_FRONTEND_API
#include <obs-frontend-api.h>
#include <util/config-file.h>
#endif
#include <cstring>
#include <string>

const char *audio_codecs[] = {"aac", "opus", nullptr};
const char *video_codecs[] = {"h264", "hevc", "av1", nullptr};

MoQService::MoQService(obs_data_t *settings, obs_service_t *)
{
	// libobs creates services without calling get_defaults.
	Defaults(settings);
	Update(settings);
}

void MoQService::Update(obs_data_t *settings)
{
	// OAuthStreamKey can edit the shared settings before Auth::Save.
	// Keep the original path (including an empty one) and refuse the start.
	if (startup != Startup::Idle && path != MoQString(settings, "key")) {
		startup = Startup::Refused;
		obs_data_set_string(settings, "key", path.c_str());
		LOG_WARNING("Disconnect the streaming account before going live with MoQ");
		return;
	}
	server = MoQString(settings, "server");
	path = MoQString(settings, "key");
	token = MoQString(settings, "bearer_token");
	invalid_url_credentials = token.empty() && !MoQPeelJwt(server, token);
	if (invalid_url_credentials) {
		LOG_WARNING("Relay URL contains an invalid or duplicate jwt parameter");
	} else if (server != MoQString(settings, "server")) {
		obs_data_set_string(settings, "server", server.c_str());
		obs_data_set_string(settings, "bearer_token", token.c_str());
	}
}

obs_properties_t *MoQService::Properties()
{
	obs_properties_t *ppts = obs_properties_create();

	obs_properties_add_text(ppts, "server", "URL", OBS_TEXT_DEFAULT);
	obs_properties_add_text(ppts, "key", "Path (optional)", OBS_TEXT_DEFAULT);

	// OBS's Stream page hides these, so set them through obs-websocket or service.json.
	// Keep the development-only certificate bypass scoped to one relay origin. Legacy
	// insecure_tls is intentionally ignored so an upgrade cannot silently disable verification.
	obs_property_t *insecure =
		obs_properties_add_text(ppts, "insecure_tls_origin", "Skip certificate verification", OBS_TEXT_DEFAULT);
	obs_property_set_long_description(
		insecure, "Development only: accepts any certificate for this TLS origin (scheme://host[:port]).");
	obs_property_t *keylog = obs_properties_add_bool(ppts, "keylog", "TLS key log");
	obs_property_set_long_description(
		keylog, "Write TLS session secrets to the file the SSLKEYLOGFILE environment variable names, to "
			"decrypt a packet capture. Anyone holding that file can read the stream. Going live fails "
			"if SSLKEYLOGFILE is unset.");
	// Editable, so a draft that is never offered by default can still be typed in.
	obs_property_t *version = obs_properties_add_list(ppts, "protocol_version", "Protocol version",
							  OBS_COMBO_TYPE_EDITABLE, OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(version,
					  "Pin the handshake to one version instead of offering every supported one.");
	obs_property_list_add_string(version, "Automatic (offer all)", "");
	for (const std::string &name : moq::versions())
		obs_property_list_add_string(version, name.c_str(), name.c_str());

	return ppts;
}

void MoQService::Defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "insecure_tls_origin", "");
	obs_data_set_default_bool(settings, "keylog", false);
	obs_data_set_default_string(settings, "protocol_version", "");
}

// The stream encoder the profile configures. OBS never says which encoder the settings it
// hands a service are for; its stream outputs, the only callers that encode with them on a
// MoQ service, build them for this one.
static std::string ProfileStreamEncoderId()
{
#ifndef MOQ_FRONTEND_API
	return {};
#else
	config_t *config = obs_frontend_get_profile_config();
	if (!config)
		return {};
	const char *mode = config_get_string(config, "Output", "Mode");
	if (mode && strcmp(mode, "Advanced") == 0) {
		const char *id = config_get_string(config, "AdvOut", "Encoder");
		return id ? id : "";
	}
	// Simple names the encoder family directly. Each codec variant uses the same keys.
	const char *name = config_get_string(config, "SimpleOutput", "StreamEncoder");
	return name && *name ? name : "x264";
#endif
}

void MoQService::ApplyEncoderSettings(obs_data_t *video_settings, obs_data_t *)
{
	if (!video_settings)
		return;
	obs_data_set_bool(video_settings, "repeat_headers", true);
	// A MoQ group starts at a keyframe, so a viewer joins only as fast as the
	// keyframe interval, and B-frames or lookahead hold every frame back.
	const long long keyint = obs_data_get_int(video_settings, "keyint_sec");
	if (keyint <= 0 || keyint > kMoQKeyintSec)
		obs_data_set_int(video_settings, "keyint_sec", kMoQKeyintSec);
	const std::string id = ProfileStreamEncoderId();
	if (id == "obs_x264" || id == "x264" || id == "x264_lowcpu") {
		obs_data_set_string(video_settings, "tune", "zerolatency");
		obs_data_set_int(video_settings, "bf", 0);
	} else if (id.find("nvenc") != std::string::npos) {
		obs_data_set_string(video_settings, "tune", "ull");
		obs_data_set_int(video_settings, "bf", 0);
		obs_data_set_bool(video_settings, "lookahead", false);
	} else if (id.rfind("obs_qsv11", 0) == 0 || id == "qsv" || id == "qsv_av1") {
		obs_data_erase(video_settings, "async_depth");
		obs_data_erase(video_settings, "la_depth");
		obs_data_set_string(video_settings, "latency", "ultra-low");
		obs_data_set_int(video_settings, "bf", 0);
	} else if (id.rfind("amd", 0) == 0 || (id.size() > 4 && id.compare(id.size() - 4, 4, "_amf") == 0)) {
		obs_data_set_int(video_settings, "bf", 0);
		obs_data_set_bool(video_settings, "pre_analysis", false);
	} else if (id.find("vaapi") != std::string::npos) {
		obs_data_set_int(video_settings, "bf", 0);
	} else if (id.rfind("com.apple.videotoolbox.videoencoder.", 0) == 0 || id.rfind("apple_", 0) == 0) {
		obs_data_set_bool(video_settings, "bframes", false);
	}
}

const char *MoQService::GetConnectInfo(enum obs_service_connect_info type)
{
	switch (type) {
	case OBS_SERVICE_CONNECT_INFO_SERVER_URL:
		return server.c_str();
	case OBS_SERVICE_CONNECT_INFO_STREAM_KEY:
		return path.c_str();
	case OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN:
		return token.empty() ? nullptr : token.c_str();
	default:
		return nullptr;
	}
}

bool MoQService::CanTryToConnect()
{
	return startup != Startup::Refused && !invalid_url_credentials && !server.empty();
}

void register_moq_service()
{
	struct obs_service_info info = {};

	info.id = "moq_service";
	info.get_name = [](void *) -> const char * {
		return "MoQ";
	};
	info.create = [](obs_data_t *settings, obs_service_t *service) -> void * {
		return settings && service ? MoQGuard([&] { return new MoQService(settings, service); }) : nullptr;
	};
	info.destroy = [](void *priv_data) {
		MoQGuard([&] { delete static_cast<MoQService *>(priv_data); });
	};
	info.update = [](void *priv_data, obs_data_t *settings) {
		if (priv_data && settings)
			MoQGuard([&] { static_cast<MoQService *>(priv_data)->Update(settings); });
	};
	info.get_properties = [](void *) -> obs_properties_t * {
		return MoQGuard(MoQService::Properties);
	};
	info.get_defaults = MoQCallback<MoQService::Defaults>;
	info.get_protocol = [](void *) -> const char * {
		return "MoQ";
	};
	info.get_url = [](void *priv_data) -> const char * {
		return priv_data ? MoQGuard([&] { return static_cast<MoQService *>(priv_data)->server.c_str(); })
				 : nullptr;
	};
	info.get_output_type = [](void *) -> const char * {
		return "moq_output";
	};
	info.apply_encoder_settings = [](void *, obs_data_t *video_settings, obs_data_t *audio_settings) {
		MoQGuard([&] { MoQService::ApplyEncoderSettings(video_settings, audio_settings); });
	};
	info.get_supported_video_codecs = [](void *) -> const char ** {
		return video_codecs;
	};
	info.get_supported_audio_codecs = [](void *) -> const char ** {
		return audio_codecs;
	};
	info.can_try_to_connect = [](void *priv_data) -> bool {
		return priv_data ? MoQGuard([&] { return static_cast<MoQService *>(priv_data)->CanTryToConnect(); })
				 : false;
	};
	info.get_connect_info = [](void *priv_data, uint32_t type) -> const char * {
		return priv_data ? MoQGuard([&] {
			return static_cast<MoQService *>(priv_data)->GetConnectInfo(
				(enum obs_service_connect_info)type);
		})
				 : nullptr;
	};
	obs_register_service(&info);
}
