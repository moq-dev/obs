// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <obs-data.h>
#include <util/base.h>
#include <exception>
#include <type_traits>

#include "logger.h"

// Neither libobs nor the worker thread can receive a C++ exception. OBS uses
// false, zero or nullptr for failure, depending on the callback.
template<typename F> auto MoQGuard(F &&call) noexcept -> decltype(call())
{
	try {
		return call();
	} catch (const std::exception &error) {
		LOG_ERROR("MoQ callback failed: %s", error.what());
	} catch (...) {
		LOG_ERROR("MoQ callback failed with an unknown exception");
	}
	return decltype(call())();
}

// For callbacks whose first argument is required (instance or settings).
template<auto Callback, typename First, typename... Args>
auto MoQCallback(First first, Args... args) noexcept -> decltype(Callback(first, args...))
{
	if (!first)
		return decltype(Callback(first, args...))();
	return MoQGuard([&] { return Callback(first, args...); });
}

inline const char *MoQString(obs_data_t *settings, const char *key)
{
	const char *value = settings ? obs_data_get_string(settings, key) : nullptr;
	return value ? value : "";
}
