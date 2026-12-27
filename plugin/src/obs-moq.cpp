// SPDX-License-Identifier: GPL-2.0-or-later
#include <obs-module.h>

#include <moq/moq.hpp>

#include "moq-guard.h"
#include "moq-audio-encoder.h"
#include "moq-output.h"
#include "moq-service.h"
#include "moq-source.h"

#ifdef MOQ_FRONTEND_ENABLED
#include "moq-dock.h"
#endif

OBS_DECLARE_MODULE()
MODULE_EXPORT const char *obs_module_description(void)
{
	return "OBS MoQ (Media over QUIC) module";
}

bool obs_module_load(void)
{
	return MoQGuard([] {
		// Use RUST_LOG env var for more verbose output
		if (auto logging = moq::log_level("info"); !logging)
			LOG_WARNING("MoQ logging unavailable: %s", logging.error().to_string().c_str());

		register_moq_audio_encoder();
		register_moq_output();
		register_moq_service();
		register_moq_source();

#ifdef MOQ_FRONTEND_ENABLED
		register_moq_dock();
#endif

		return true;
	});
}

// OBS unloads modules after it has destroyed every output and source, so none of
// their continuations can still run. What remains is moq-ffi's runtime thread and
// the thread that polls its futures, both running code in this module: stop them
// before it is unmapped, or a thread still inside it crashes the process on exit.
void obs_module_unload(void)
{
	LOG_INFO("Stopping the MoQ runtime");
	MoQGuard([] { moq::shutdown(); });
	LOG_INFO("MoQ runtime stopped");
}
