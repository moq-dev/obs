/*
SPDX-License-Identifier: GPL-2.0-or-later
Plugin Name
Copyright (C) <Year> <Developer> <Email Address>

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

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
OBS_MODULE_USE_DEFAULT_LOCALE("obs-moq", "en-US")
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
